#include <algorithm>
#include <cstring>
#include <random>

#include "fault_file.h"

namespace qcow2_test {

namespace {

constexpr u64 sector_bytes = 512;

// One sector's share of a pending operation, applied whole or not at all.
struct PIECE {
    u64 op{};
    u64 piece{};
};

void put(std::vector<u8> &file, u64 offset, std::span<const u8> in) {
    if (offset + in.size() > file.size()) file.resize(offset + in.size(), 0);
    std::memcpy(file.data() + offset, in.data(), in.size());
}

} // namespace

std::vector<u8> fault_state::power_loss(u64 seed, f64 keep) const {
    std::mt19937_64 random(seed);
    std::bernoulli_distribution kept(keep);
    // The barrier the storage got past: every operation before it arrived, in order. Half the time the
    // last one, as if each barrier had been a flush.
    const u64 cut = std::bernoulli_distribution(0.5)(random) ? barriers
                                                              : std::uniform_int_distribution<u64>(0, barriers)(random);
    std::vector<u8> file = durable;
    std::vector<PIECE> pieces;
    const auto apply = [&](const PIECE &p) {
        const op_record &op = pending[p.op];
        if (op.kind == OK_set_size) {
            file.resize(op.offset, 0);
            return;
        }
        const auto &[at, bytes] = pending_sectors[p.op][p.piece];
        put(file, at, bytes);
    };
    for (u64 n = 0; n < pending.size(); ++n) {
        if (pending[n].order > cut) continue;
        const u64 count = pending[n].kind == OK_set_size ? 1 : pending_sectors[n].size();
        for (u64 p = 0; p < count; ++p) {
            if (pending[n].order < cut) apply(PIECE{n, p});
            else if (kept(random)) pieces.push_back(PIECE{n, p});
        }
    }
    std::shuffle(pieces.begin(), pieces.end(), random);
    for (const PIECE &p : pieces) apply(p);
    return file;
}

void fault_state::restart(std::vector<u8> bytes) {
    durable = bytes;
    current = std::move(bytes);
    pending.clear();
    pending_sectors.clear();
    barriers = 0;
    dead = false;
}

std::unique_ptr<fault_file> make_fault_file(std::vector<u8> bytes, std::shared_ptr<fault_state> *state) {
    auto shared = std::make_shared<fault_state>();
    shared->restart(std::move(bytes));
    if (state) *state = shared;
    return std::make_unique<fault_file>(shared);
}

op_record &fault_file::record(op_kinds kind, u64 offset, u64 requested) {
    op_record r;
    r.serial = ++state->serial;
    r.kind = kind;
    r.offset = offset;
    r.requested = requested;
    r.epoch = state->epoch;
    r.order = state->barriers;
    state->history.push_back(r);
    return state->history.back();
}

void fault_file::injected_fault() {
    if (state->die_on_fault) state->dead = true;
}

void fault_file::apply_write(u64 offset, std::span<const u8> in) {
    put(state->current, offset, in);
    op_record r = state->history.back();
    r.bytes = in.size();
    state->pending.push_back(r);
    std::vector<std::pair<u64, std::vector<u8>>> sectors;
    const std::vector<u8> &now = state->current;
    for (u64 s = offset / sector_bytes; in.size() && s <= (offset + in.size() - 1) / sector_bytes; ++s) {
        const u64 at = s * sector_bytes;
        const u64 end = std::min<u64>(now.size(), at + sector_bytes);
        sectors.emplace_back(at, std::vector<u8>(now.begin() + static_cast<std::ptrdiff_t>(at),
                                                 now.begin() + static_cast<std::ptrdiff_t>(end)));
    }
    state->pending_sectors.push_back(std::move(sectors));
}

bool fault_file::read_at(u64 offset, std::span<u8> out) {
    const u64 n = ++state->reads;
    if (offset > state->current.size() || out.size() > state->current.size() - offset) {
        ++state->out_of_bounds_reads;
        return false;
    }
    if (state->fail_read && (n == state->fail_read || (state->fail_reads_from && n > state->fail_read))) return false;
    if (!out.empty()) std::memcpy(out.data(), state->current.data() + offset, out.size());
    return true;
}

bool fault_file::write_at(u64 offset, std::span<const u8> in) {
    const u64 n = ++state->writes;
    op_record &r = record(OK_write, offset, in.size());
    if (state->dead || n == state->fail_write) {
        r.failed = true;
        if (n == state->fail_write) injected_fault();
        return false;
    }
    if (n == state->short_write) {
        const u64 part = std::min<u64>(state->short_bytes, in.size());
        r.failed = true;
        r.bytes = part;
        apply_write(offset, in.first(part));
        injected_fault();
        return false;
    }
    r.bytes = in.size();
    apply_write(offset, in);
    return true;
}

bool fault_file::flush() {
    const u64 n = ++state->flushes;
    op_record &r = record(OK_flush, 0, 0);
    if (state->dead || n == state->fail_flush) {
        r.failed = true;
        if (n == state->fail_flush) injected_fault();
        return false;
    }
    state->durable = state->current;
    state->pending.clear();
    state->pending_sectors.clear();
    state->barriers = 0;
    ++state->epoch;
    return true;
}

bool fault_file::barrier() {
    const u64 n = ++state->flushes;
    op_record &r = record(OK_barrier, 0, 0);
    if (state->dead || n == state->fail_flush) {
        r.failed = true;
        if (n == state->fail_flush) injected_fault();
        return false;
    }
    ++state->barriers;
    return true;
}

bool fault_file::set_size(u64 bytes) {
    op_record &r = record(OK_set_size, bytes, 0);
    if (state->dead) {
        r.failed = true;
        return false;
    }
    state->current.resize(bytes, 0);
    state->pending.push_back(r);
    state->pending_sectors.emplace_back();
    return true;
}

bool fault_file::punch_hole(u64 offset, u64 bytes) {
    op_record &r = record(OK_punch, offset, bytes);
    if (state->dead) {
        r.failed = true;
        return false;
    }
    if (!state->punch_zeroes || offset >= state->current.size()) return true;
    const u64 n = std::min(bytes, state->current.size() - offset);
    const std::vector<u8> zeros(n, 0);
    r.bytes = n;
    apply_write(offset, zeros);
    return true;
}

} // namespace qcow2_test
