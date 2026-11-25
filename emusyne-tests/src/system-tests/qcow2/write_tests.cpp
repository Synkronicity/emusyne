#include <algorithm>
#include <condition_variable>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <thread>

#include "helpers/qcow2/qcow2_format.h"
#include "qcow2_host.h"

#include "disk_model.h"
#include "support.h"
#include "synth_image.h"
#include "tests.h"

namespace qcow2_test {

namespace {

using qcow2::get_be;
using qcow2::put_be;

// Files a writable image opens by name; each is shared, so what the image writes stays.
using shared_files = std::map<std::string, std::shared_ptr<fault_state>>;

qcow2::open_options writer_options(shared_files *files, u64 cache_bytes = 1 << 20) {
    qcow2::open_options options = memory_options(nullptr, cache_bytes);
    options.writable = true;
    if (files) {
        options.open_file = [files](const qcow2::file_request &request, std::string &opened, std::string &error)
            -> std::unique_ptr<qcow2::file_io> {
            const auto found = files->find(std::string(request.stored_name));
            if (found == files->end()) {
                error = "no such file";
                return nullptr;
            }
            opened = found->first;
            return std::make_unique<fault_file>(found->second);
        };
    }
    return options;
}

std::unique_ptr<qcow2::image> open_state(std::shared_ptr<fault_state> state, const qcow2::open_options &options,
                                         std::string &error) {
    auto img = std::make_unique<qcow2::image>();
    if (!img->open(std::make_unique<fault_file>(state), "memory.qcow2", options, error)) return nullptr;
    return img;
}

std::shared_ptr<fault_state> state_of(std::vector<u8> bytes) {
    std::shared_ptr<fault_state> state;
    make_fault_file(std::move(bytes), &state);
    return state;
}

std::vector<u8> pattern_bytes(u64 seed, u64 offset, u64 length) {
    std::vector<u8> out(length);
    for (u64 n = 0; n < length; ++n) out[n] = static_cast<u8>((seed * 0x9e37 + (offset + n) * 0x45 + ((offset + n) >> 9) * 7) >> 3);
    return out;
}

std::string describe(const qcow2::check_report &r) {
    return std::to_string(r.corruptions) + " corruptions, " + std::to_string(r.leaks) + " leaks, " +
           std::to_string(r.check_errors) + " errors" + (r.messages.empty() ? "" : ": " + r.messages[0]);
}

bool disk_is(qcow2::image &img, u32 snapshot, const disk_model &want) {
    std::vector<u8> got(want.size);
    const bool ok = snapshot == ~0u ? img.read(0, got) : img.read_snapshot(snapshot, 0, got);
    return ok && got == want.bytes(0, want.size);
}

// The base images the writer is tried on.
struct BASE {
    std::string name;
    synth_spec spec;
    bool snapshots{true};
    bool crash{true};
};

std::vector<BASE> bases() {
    std::vector<BASE> out;
    synth_spec plain;
    plain.size = 2 << 20;
    plain.clusters = {{0, SK_data, 1}, {3, SK_compressed, 2}, {5, SK_zero, 0}, {9, SK_data, 3}};
    out.push_back({"v3 64k", plain});
    synth_spec shared = plain;
    shared.snapshot = true;
    out.push_back({"v3 64k with a snapshot", shared});
    synth_spec v2 = plain;
    v2.version = 2;
    v2.cluster_bits = 12;
    v2.clusters = {{0, SK_data, 1}, {7, SK_compressed, 2}, {100, SK_data, 3}};
    out.push_back({"v2 4k", v2});
    synth_spec tiny = plain;
    tiny.cluster_bits = 9;
    tiny.refcount_order = 6;
    tiny.size = 3 << 20;
    tiny.clusters = {{0, SK_data, 1}, {70, SK_data, 2}};
    out.push_back({"512 B clusters, 64-bit refcounts (the refcount table grows)", tiny});
    synth_spec one_bit = plain;
    one_bit.cluster_bits = 12;
    one_bit.refcount_order = 0;
    out.push_back({"4k clusters, 1-bit refcounts", one_bit, false});
    synth_spec two_bit = plain;
    two_bit.refcount_order = 1;
    out.push_back({"2-bit refcounts", two_bit});
    synth_spec x = plain;
    x.cluster_bits = 14;
    x.extended_l2 = true;
    x.backing = "base.raw";
    x.clusters = {{0, SK_data, 1, 0x0000'00ff, 0x0000'ff00}, {2, SK_compressed, 2}, {4, SK_zero, 0}};
    out.push_back({"extended L2 over a raw backing file", x});
    synth_spec over = plain;
    over.backing = "base.raw";
    over.backing_format = "raw";
    out.push_back({"v3 over a raw backing file", over});
    synth_spec big = plain;
    big.cluster_bits = 21;
    big.size = 12 << 20;
    big.clusters = {{0, SK_data, 1}, {3, SK_compressed, 2}};
    out.push_back({"2 MB clusters", big});
    return out;
}

std::vector<u8> backing_bytes() {
    return pattern_bytes(77, 0, 1536 << 10);
}

// What a disk may hold after a power loss: everything durable, and per sector either its durable
// contents or one of the versions written since.
struct CRASH_MODEL {
    disk_model durable;
    disk_model current;
    std::map<u64, std::vector<std::vector<u8>>> versions;
    std::map<std::string, disk_model> snapshots;

    void write(u64 offset, std::span<const u8> bytes) {
        current.write(offset, bytes);
        for (u64 s = offset / 512; s <= (offset + bytes.size() - 1) / 512; ++s) {
            versions[s].push_back(current.bytes(s * 512, std::min<u64>(512, current.size - s * 512)));
        }
    }

    void flushed() {
        durable = current;
        versions.clear();
    }
};

enum op_kinds_w {
    OW_write,
    OW_flush,
    OW_create,
    OW_delete,
    OW_goto,
    OW_strip,
    OW_reopen,
    OW_discard,
    OW_epoch, // one step of a write-back with the lock let go: begin, the three writes, finish
};

struct OP {
    op_kinds_w kind{};
    u64 offset{};
    u64 bytes{};
    u64 seed{};
    std::string name;
};

// A random sequence of operations on a disk of this size.
std::vector<OP> random_ops(std::mt19937_64 &random, u64 size, u64 cluster, u32 count, bool snapshots,
                           bool epochs = false) {
    std::vector<OP> ops;
    u32 names = 0;
    std::vector<std::string> made;
    for (u32 n = 0; n < count; ++n) {
        OP op;
        if (epochs && random() % 2) {
            op.kind = OW_epoch;
            ops.push_back(op);
            continue;
        }
        const u32 pick = static_cast<u32>(random() % 20);
        if (pick < 11) {
            op.kind = OW_write;
            const u64 span = random() % 3 == 0 ? 3 * cluster : std::min<u64>(cluster, 8192);
            op.bytes = 1 + random() % std::min<u64>(span, size);
            op.offset = random() % (size - op.bytes + 1);
            if (random() % 4 == 0) op.offset = op.offset / 512 * 512;
            op.seed = random();
        } else if (pick < 13) {
            op.kind = OW_flush;
        } else if (pick < 15 && snapshots) {
            op.kind = OW_create;
            op.name = "s" + std::to_string(names++);
            made.push_back(op.name);
        } else if (pick < 16 && snapshots && !made.empty()) {
            op.kind = OW_delete;
            op.name = made[random() % made.size()];
        } else if (pick < 17 && snapshots && !made.empty()) {
            op.kind = OW_goto;
            op.name = made[random() % made.size()];
        } else if (pick < 18 && snapshots) {
            op.kind = OW_strip;
        } else if (pick < 19) {
            op.kind = OW_reopen;
        } else {
            // A discard of up to four clusters, now and then to the disk's end.
            op.kind = OW_discard;
            op.bytes = 1 + random() % std::min<u64>(4 * cluster, size);
            op.offset = random() % (size - op.bytes + 1);
            if (random() % 3 == 0) op.offset = op.offset / cluster * cluster;
            if (random() % 5 == 0) op.bytes = size - op.offset;
        }
        ops.push_back(op);
    }
    return ops;
}

struct RUNNER {
    std::shared_ptr<fault_state> state;
    shared_files files;
    std::unique_ptr<qcow2::image> img;
    CRASH_MODEL model;
    u64 cache_bytes{1 << 20};
    std::string error;
    qcow2::image::EPOCH epoch;
    u32 epoch_step{};
    bool epoch_open{};
    bool epoch_failed{};

    bool open() {
        img = open_state(state, writer_options(&files, cache_bytes), error);
        epoch_open = epoch_failed = false;
        if (img) img->set_epoch_wait([this] { finish_open_epoch(); });
        return img != nullptr;
    }

    bool finish_epoch() {
        epoch_open = false;
        return img->finish_epoch(epoch, !epoch_failed);
    }

    void step_epoch() {
        if (!img->write_epoch(epoch, epoch_step)) epoch_failed = true;
        ++epoch_step;
    }

    // What the machine's thread waits for: the open epoch is written out by the other one.
    void finish_open_epoch() {
        while (epoch_open && epoch_step < qcow2::image::epoch_steps && !epoch_failed) step_epoch();
        if (epoch_open) static_cast<void>(finish_epoch());
    }

    bool run_epoch() {
        if (!epoch_open) {
            epoch_failed = false;
            epoch_step = 0;
            const qcow2::image::epoch_starts begun = img->begin_epoch(epoch);
            epoch_open = begun == qcow2::image::ES_begun;
            return begun != qcow2::image::ES_failed;
        }
        if (epoch_step < qcow2::image::epoch_steps && !epoch_failed) {
            step_epoch();
            return !epoch_failed;
        }
        return finish_epoch() && img->settle_frees();
    }

    i64 index_of(const std::string &name) const {
        for (u64 n = 0; n < img->snapshots().size(); ++n) {
            if (img->snapshots()[n].name == name) return static_cast<i64>(n);
        }
        return -1;
    }

    // Runs one operation, the model following what succeeded; false when the image refused or failed.
    bool run(const OP &op) {
        switch (op.kind) {
            case OW_write: {
                const std::vector<u8> bytes = pattern_bytes(op.seed, op.offset, op.bytes);
                model.write(op.offset, bytes);
                return img->write(op.offset, bytes);
            }
            case OW_flush:
                if (!img->flush()) return false;
                model.flushed();
                return true;
            case OW_create: {
                const bool ok = img->create_snapshot({op.name, 1'700'000'000, 0, 0});
                if (!ok && (state->dead || img->write_failed())) return false;
                // A snapshot that would overflow a refcount is refused once the writes are durable.
                model.flushed();
                if (ok) model.snapshots[op.name] = model.current;
                return true;
            }
            case OW_delete: {
                const i64 n = index_of(op.name);
                if (n < 0) return true;
                if (!img->delete_snapshot(static_cast<u32>(n))) return false;
                model.flushed();
                model.snapshots.erase(op.name);
                return true;
            }
            case OW_goto: {
                const i64 n = index_of(op.name);
                if (n < 0) return true;
                const bool ok = img->goto_snapshot(static_cast<u32>(n));
                if (!ok && (state->dead || img->write_failed())) return false;
                if (ok) model.current = model.snapshots.at(op.name);
                model.flushed();
                return true;
            }
            case OW_strip:
                if (!img->delete_all_snapshots()) return false;
                model.flushed();
                model.snapshots.clear();
                return true;
            case OW_reopen:
                if (!img->close()) return false;
                model.flushed();
                img.reset();
                return open();
            case OW_epoch: return run_epoch();
            case OW_discard: {
                // The whole clusters in the range read as zeros; version 2 over a backing file keeps them.
                const u64 cluster = img->layout().cluster_size;
                const u64 size = model.current.size;
                const bool kept = img->info().version < 3 && !img->layout().extended_l2 && !img->backing_name().empty();
                const u64 first = (op.offset + cluster - 1) / cluster * cluster;
                const u64 end = op.offset + op.bytes == size ? size : (op.offset + op.bytes) / cluster * cluster;
                if (!kept && end > first) model.write(first, std::vector<u8>(end - first, 0));
                return img->discard(op.offset, op.bytes);
            }
        }
        return false;
    }
};

// The checks after a power loss with an operation in flight: the image opens, check() finds no
// corruption, the live disk holds its durable contents with each sector written since either old or
// new (or, for an interrupted goto, the snapshot's disk), and every snapshot reads as it did.
void verify_crash(const std::vector<u8> &bytes, const RUNNER &r, const OP *in_flight, const std::string &label) {
    memory_files backing;
    for (const auto &[name, st] : r.files) backing[name] = st->durable;
    opened_image o = open_memory(bytes, memory_options(&backing));
    if (!check(o.img != nullptr, label + ": opens after the power loss (" + o.error + ")")) return;
    qcow2::image &img = *o.img;
    const qcow2::check_report report = img.check();
    // A snapshot deletion cut off between its refcount and OFLAG_COPIED writes leaves the flag clear
    // on a refcount of 1, marked dirty (repaired by the next writable open); version 2 has no dirty bit.
    const bool v2 = img.info().version < 3;
    const u64 allowed = img.dirty() || v2 ? report.copied_unset : 0;
    if (!check(report.corruptions == allowed && !report.check_errors, label + ": no corruption (" + describe(report) + ")") &&
        std::getenv("QCOW2_WRITE_DEBUG")) {
        for (const std::string &m : report.messages) std::fprintf(stderr, "    %s\n", m.c_str());
    }
    std::vector<u8> live(r.model.current.size);
    if (!check(img.read(0, live), label + ": the live disk reads (" + img.error() + ")")) return;
    bool sectors_ok = true;
    for (u64 s = 0; s * 512 < live.size() && sectors_ok; ++s) {
        const u64 n = std::min<u64>(512, live.size() - s * 512);
        const std::vector<u8> got(live.begin() + static_cast<std::ptrdiff_t>(s * 512),
                                  live.begin() + static_cast<std::ptrdiff_t>(s * 512 + n));
        if (got == r.model.durable.bytes(s * 512, n)) continue;
        const auto found = r.model.versions.find(s);
        sectors_ok = found != r.model.versions.end() &&
                     std::find(found->second.begin(), found->second.end(), got) != found->second.end();
        if (!sectors_ok && std::getenv("QCOW2_WRITE_DEBUG")) {
            const std::vector<u8> old = r.model.durable.bytes(s * 512, n);
            std::fprintf(stderr, "    sector %" PRIu64 " reads %02x %02x.. durable %02x %02x.., %zu versions, in flight %d\n", s,
                         got[0], got[1], old[0], old[1], found == r.model.versions.end() ? 0 : found->second.size(),
                         in_flight ? static_cast<int>(in_flight->kind) : -1);
        }
    }
    if (!sectors_ok && in_flight && in_flight->kind == OW_goto && r.model.snapshots.count(in_flight->name)) {
        sectors_ok = live == r.model.snapshots.at(in_flight->name).bytes(0, live.size());
    }
    check(sectors_ok, label + ": every live sector is durable, or old or new since the last flush");
    std::set<std::string> present;
    for (u32 n = 0; n < img.snapshots().size(); ++n) {
        const std::string &name = img.snapshots()[n].name;
        present.insert(name);
        const bool creating = in_flight && in_flight->kind == OW_create && in_flight->name == name;
        if (!check(r.model.snapshots.count(name) || creating, label + ": snapshot " + name + " is one that was made"))
            continue;
        const disk_model &want = creating ? r.model.current : r.model.snapshots.at(name);
        check(disk_is(img, n, want), label + ": snapshot " + name + " is unchanged");
    }
    for (const auto &[name, disk] : r.model.snapshots) {
        const bool going = in_flight && ((in_flight->kind == OW_delete && in_flight->name == name) ||
                                         in_flight->kind == OW_strip);
        check(present.count(name) || going, label + ": snapshot " + name + " survives");
    }
    check(o.state->out_of_bounds_reads == 0, label + ": no reads past the file");
    // The image carries on: a write and a flush after it leave it consistent.
    shared_files files;
    for (const auto &[name, st] : r.files) files[name] = state_of(st->durable);
    std::string error;
    auto again = open_state(state_of(bytes), writer_options(&files), error);
    if (!check(again != nullptr, label + ": opens to write after the power loss (" + error + ")")) return;
    const std::vector<u8> more = pattern_bytes(99, 0, 3000);
    check(again->write(again->size() / 3, more) && again->flush(), label + ": writes after the power loss");
    const qcow2::check_report after = again->check();
    check(after.corruptions == (v2 ? after.copied_unset : 0) && !after.check_errors && !again->dirty(),
          label + ": consistent after writing on (" + describe(after) + ")");
}

std::vector<u8> base_image(const BASE &b, shared_files &files, image_model *expected) {
    const synth_image s = build_image(b.spec);
    files.clear();
    memory_files backing;
    if (!b.spec.backing.empty()) {
        files[b.spec.backing] = state_of(backing_bytes());
        backing[b.spec.backing] = backing_bytes();
    }
    if (expected) {
        // The disk as the image reads it, unallocated clusters from the backing file.
        opened_image o = open_memory(s.image, memory_options(&backing));
        std::vector<u8> disk(b.spec.size, 0);
        check(o.img && o.img->read(0, disk), b.name + ": the base reads");
        expected->live.size = b.spec.size;
        expected->live.write(0, disk);
    }
    return s.image;
}

// A sequence run whole, its model checked as it goes, the image consistent and leak-free at the end.
void run_sequence(const BASE &b, u64 seed, u32 count, u64 cache_bytes, bool epochs = false) {
    RUNNER r;
    image_model start;
    r.state = state_of(base_image(b, r.files, &start));
    r.cache_bytes = cache_bytes;
    r.model.durable = r.model.current = start.live;
    const std::string label = b.name + " seed " + std::to_string(seed) + " cache " + std::to_string(cache_bytes);
    if (!check(r.open(), label + ": opens writable (" + r.error + ")")) return;
    for (u32 n = 0; n < r.img->snapshots().size(); ++n) r.model.snapshots[r.img->snapshots()[n].name] = start.live;
    std::mt19937_64 random(seed);
    const std::vector<OP> ops = random_ops(random, b.spec.size, 1ull << b.spec.cluster_bits, count, b.snapshots, epochs);
    for (const OP &op : ops) {
        if (!r.run(op)) {
            check(false, label + ": operation " + std::to_string(op.kind) + " (" + r.img->error() + ")");
            return;
        }
        if (op.kind != OW_write && !check(disk_is(*r.img, ~0u, r.model.current), label + ": the live disk after op " +
                                                                                       std::to_string(op.kind)))
            return;
    }
    check(r.img->close(), label + ": closes");
    std::string error;
    memory_files backing;
    for (const auto &[name, st] : r.files) backing[name] = st->durable;
    opened_image o = open_memory(r.state->durable, memory_options(&backing));
    if (!check(o.img != nullptr, label + ": reopens (" + o.error + ")")) return;
    check(disk_is(*o.img, ~0u, r.model.current), label + ": the live disk after reopening");
    for (u32 n = 0; n < o.img->snapshots().size(); ++n) {
        const std::string &name = o.img->snapshots()[n].name;
        check(r.model.snapshots.count(name) && disk_is(*o.img, n, r.model.snapshots.at(name)),
              label + ": snapshot " + name);
    }
    check(o.img->snapshots().size() == r.model.snapshots.size(), label + ": the snapshot count");
    const qcow2::check_report report = o.img->check();
    check(report.clean(), label + ": clean, no leaks (" + describe(report) + ")");
}

// Power losses during a sequence: after every write (exhaustive) or at random writes.
void crash_sequence(const BASE &b, u64 seed, u32 count, bool exhaustive, u32 losses, bool epochs = false) {
    shared_files files;
    image_model start;
    const std::vector<u8> first = base_image(b, files, &start);
    std::mt19937_64 random(seed);
    const std::vector<OP> ops = random_ops(random, b.spec.size, 1ull << b.spec.cluster_bits, count, b.snapshots, epochs);
    u64 total = 0;
    {
        RUNNER r;
        r.state = state_of(first);
        r.files = files;
        if (!r.open()) return;
        for (const OP &op : ops) r.run(op);
        r.img.reset();
        total = r.state->writes;
    }
    std::mt19937_64 pick(seed ^ 0x5eed);
    std::vector<u64> points;
    if (exhaustive) for (u64 k = 0; k <= total; ++k) points.push_back(k);
    else for (u32 n = 0; n < losses; ++n) points.push_back(pick() % (total + 1));
    for (u64 k : points) {
        RUNNER r;
        r.state = state_of(first);
        r.files = files;
        r.model.durable = r.model.current = start.live;
        if (!r.open()) return;
        for (u32 n = 0; n < r.img->snapshots().size(); ++n) r.model.snapshots[r.img->snapshots()[n].name] = start.live;
        r.state->fail_write = k + 1;
        r.state->die_on_fault = true;
        const OP *in_flight = nullptr;
        for (const OP &op : ops) {
            if (!r.run(op)) {
                if (r.state->dead) {
                    in_flight = &op;
                    break;
                }
            }
        }
        const std::string label = b.name + " seed " + std::to_string(seed) + " power loss after write " +
                                  std::to_string(k) + "/" + std::to_string(total);
        const std::vector<u8> none = r.state->power_loss_none();
        const std::vector<u8> all = r.state->power_loss_all();
        verify_crash(none, r, in_flight, label + " (nothing pending)");
        verify_crash(all, r, in_flight, label + " (everything pending)");
        for (u64 s = 0; s < 2; ++s) verify_crash(r.state->power_loss(seed * 31 + k * 7 + s), r, in_flight, label + " (random)");
        r.img.reset();
    }
}

// A write-back whose data does not reach the drive fails what comes after it, although the system has nothing
// more to report, and the image says so once, whoever asks first.
void failed_epoch() {
    for (u32 step = 0; step < qcow2::image::epoch_steps; ++step) {
        const std::string name = "a write-back failing at step " + std::to_string(step) + ": ";
        std::shared_ptr<fault_state> state = state_of({});
        std::string error;
        {
            fault_file file(state);
            check(qcow2::create(file, 64 << 20, error), name + "created");
        }
        qcow2::open_options options = memory_options();
        options.writable = true;
        auto img = open_state(state, options, error);
        if (!check(img != nullptr, name + "opened: " + error)) return;
        const std::vector<u8> data = pattern_bytes(1, 0, 65536);
        check(img->write(0, data), name + "written");
        qcow2::image::EPOCH epoch;
        check(img->begin_epoch(epoch) == qcow2::image::ES_begun && img->epoch_in_flight(), name + "begun");
        qcow2::image::EPOCH another;
        check(img->begin_epoch(another) == qcow2::image::ES_nothing, name + "one at a time");
        state->fail_flush = state->flushes + 1 + step;
        bool written = true;
        for (u32 n = 0; n < qcow2::image::epoch_steps && written; ++n) written = img->write_epoch(epoch, n);
        check(!written, name + "it fails");
        check(!img->finish_epoch(epoch, written) && !img->epoch_in_flight(), name + "and is finished as failed");
        check(!img->flush() && img->write_failed(), name + "the next flush fails");
        check(!img->write(0, data) && !img->write_tables() && !img->flush(), name + "and so does all after it");
    }
}

// A cluster discarded while a write-back is under way is not used again before the tables without it are on the
// drive: a power loss would leave the old guest cluster reading what replaced it.
void reused_cluster() {
    for (u32 steps = 0; steps <= qcow2::image::epoch_steps; ++steps) {
        const std::string name = "a discard while a write-back has done " + std::to_string(steps) + " steps: ";
        std::shared_ptr<fault_state> state = state_of({});
        std::string error;
        const u64 cluster = 65536;
        {
            fault_file file(state);
            check(qcow2::create(file, 64 << 20, error), name + "created");
        }
        qcow2::open_options options = memory_options();
        options.writable = true;
        auto img = open_state(state, options, error);
        if (!check(img != nullptr, name + "opened: " + error)) return;
        const std::vector<u8> first = pattern_bytes(1, 0, cluster), other = pattern_bytes(2, 5 * cluster, cluster);
        const std::vector<u8> later = pattern_bytes(3, 7 * cluster, cluster);
        check(img->write(0, first) && img->flush(), name + "a cluster durably written");
        check(img->write(5 * cluster, other), name + "another one");
        qcow2::image::EPOCH epoch;
        check(img->begin_epoch(epoch) == qcow2::image::ES_begun, name + "a write-back begins");
        for (u32 n = 0; n < steps; ++n) check(img->write_epoch(epoch, n), name + "writes");
        check(img->discard(0, cluster), name + "the first is discarded");
        for (u32 n = steps; n < qcow2::image::epoch_steps; ++n) check(img->write_epoch(epoch, n), name + "writes on");
        check(img->finish_epoch(epoch, true) && img->settle_frees(), name + "and finishes");
        check(img->write(7 * cluster, later), name + "a third one written");
        for (const bool all : {false, true}) {
            const std::vector<u8> bytes = all ? state->power_loss_all() : state->power_loss_none();
            opened_image o = open_memory(bytes, memory_options());
            std::vector<u8> got(cluster), zero(cluster, 0);
            check(o.img && o.img->read(0, got) && (got == first || got == zero),
                  name + "after a power loss the first reads as it did or zeros, not what replaced it");
        }
        check(img->begin_epoch(epoch) == qcow2::image::ES_begun, name + "another write-back");
        for (u32 n = 0; n < qcow2::image::epoch_steps; ++n) check(img->write_epoch(epoch, n), name + "writes");
        check(img->finish_epoch(epoch, true) && img->settle_frees(), name + "finishes");
        check(img->close(), name + "closes");
        img.reset();
        opened_image o = open_memory(state->durable, memory_options());
        std::vector<u8> got(cluster), zero(cluster, 0);
        check(o.img && o.img->read(0, got) && got == zero, name + "the first is gone");
        check(o.img->read(7 * cluster, got) && got == later, name + "the third stays");
        const qcow2::check_report report = o.img->check();
        check(report.clean(), name + "clean, no leaks (" + describe(report) + ")");
    }
}

// A flush after a write-back is a flush of its tables too, although nothing was written since the flush before.
void flushed_epoch() {
    std::shared_ptr<fault_state> state = state_of({});
    std::string error;
    const u64 cluster = 65536;
    {
        fault_file file(state);
        check(qcow2::create(file, 64 << 20, error), "flushed epoch: created");
    }
    qcow2::open_options options = memory_options();
    options.writable = true;
    auto img = open_state(state, options, error);
    if (!check(img != nullptr, "flushed epoch: opened: " + error)) return;
    // The one discarded is not the file's last, which a flush would cut off and make durable.
    check(img->write(0, pattern_bytes(1, 0, cluster)) && img->write(cluster, pattern_bytes(2, cluster, cluster)) &&
              img->flush(), "flushed epoch: two clusters durably written");
    check(img->discard(0, cluster), "flushed epoch: the first discarded");
    qcow2::image::EPOCH epoch;
    for (u32 round = 0; round < 2; ++round) { // the tables without the cluster, then its count
        check(img->begin_epoch(epoch) == qcow2::image::ES_begun, "flushed epoch: a write-back begins");
        for (u32 n = 0; n < qcow2::image::epoch_steps; ++n) check(img->write_epoch(epoch, n), "flushed epoch: writes");
        check(img->finish_epoch(epoch, true) && img->settle_frees(), "flushed epoch: finishes");
    }
    check(img->begin_epoch(epoch) == qcow2::image::ES_nothing && img->flush(), "flushed epoch: nothing left, flushed");
    opened_image o = open_memory(state->power_loss_none(), memory_options());
    std::vector<u8> got(cluster), zero(cluster, 0);
    check(o.img && o.img->read(0, got) && got == zero, "flushed epoch: the discard is durable");
}

// The front end's arrangement: one thread writes out epochs, another uses the disk, the lock in between.
struct locked_file final : qcow2::file_io {
    explicit locked_file(std::shared_ptr<fault_state> state) : inner(std::move(state)) {}
    bool read_at(u64 offset, std::span<u8> out) override {
        const std::lock_guard<std::mutex> hold(lock);
        return inner.read_at(offset, out);
    }
    bool write_at(u64 offset, std::span<const u8> in) override {
        const std::lock_guard<std::mutex> hold(lock);
        return inner.write_at(offset, in);
    }
    bool flush() override {
        const std::lock_guard<std::mutex> hold(lock);
        return inner.flush();
    }
    bool barrier() override {
        const std::lock_guard<std::mutex> hold(lock);
        return inner.barrier();
    }
    [[nodiscard]] u64 size() const override {
        const std::lock_guard<std::mutex> hold(lock);
        return inner.size();
    }
    bool set_size(u64 bytes) override {
        const std::lock_guard<std::mutex> hold(lock);
        return inner.set_size(bytes);
    }
    bool punch_hole(u64 offset, u64 bytes) override {
        const std::lock_guard<std::mutex> hold(lock);
        return inner.punch_hole(offset, bytes);
    }
    mutable std::mutex lock;
    fault_file inner;
};

void threaded_epochs() {
    for (u64 seed = 1; seed <= 6; ++seed) {
        const std::string name = "two threads, seed " + std::to_string(seed) + ": ";
        std::shared_ptr<fault_state> state = state_of({});
        std::string error;
        const u64 size = 48 << 20;
        {
            fault_file file(state);
            check(qcow2::create(file, size, error), name + "created");
        }
        auto img = std::make_unique<qcow2::image>();
        qcow2::open_options options = memory_options(nullptr, seed % 2 ? 1 << 20 : 1 << 14);
        options.writable = true;
        check(img->open(std::make_unique<locked_file>(state), "memory.qcow2", options, error), name + "opened");
        std::mutex lock;
        std::condition_variable done;
        u32 waiters = 0;
        u32 epochs = 0;
        bool stop = false, failed = false;
        img->set_epoch_wait([&] {
            std::unique_lock<std::mutex> again(lock, std::adopt_lock);
            ++waiters;
            done.wait(again, [&] { return !img->epoch_in_flight(); });
            --waiters;
            again.release();
        });
        std::thread writer([&] {
            std::unique_lock<std::mutex> hold(lock);
            while (!stop) {
                qcow2::image::EPOCH epoch;
                if (img->begin_epoch(epoch) != qcow2::image::ES_begun) {
                    hold.unlock();
                    std::this_thread::sleep_for(std::chrono::microseconds(50));
                    hold.lock();
                    continue;
                }
                hold.unlock();
                bool written = true;
                for (u32 n = 0; n < qcow2::image::epoch_steps && written; ++n) written = img->write_epoch(epoch, n);
                hold.lock();
                failed |= !img->finish_epoch(epoch, written);
                ++epochs;
                done.notify_all();
                if (!waiters && !img->settle_frees()) failed = true;
            }
        });
        disk_model want;
        want.size = size;
        std::mt19937_64 random(seed);
        for (u32 n = 0; n < 1500; ++n) {
            if (n % 3 == 0) std::this_thread::sleep_for(std::chrono::microseconds(150));
            const std::lock_guard<std::mutex> hold(lock);
            const u64 bytes = 1 + random() % (random() % 4 ? 20000 : 200000);
            const u64 offset = random() % (size - bytes);
            const u32 pick = static_cast<u32>(random() % 30);
            if (pick == 0) {
                check(img->flush(), name + "flush (" + img->error() + ")");
            } else if (pick < 4) {
                const u64 cluster = 65536, first = (offset + cluster - 1) / cluster * cluster;
                const u64 end = offset + bytes >= first ? (offset + bytes) / cluster * cluster : first;
                if (end > first) want.write(first, std::vector<u8>(end - first, 0));
                check(img->discard(offset, bytes), name + "discard (" + img->error() + ")");
            } else {
                const std::vector<u8> data = pattern_bytes(random(), offset, bytes);
                want.write(offset, data);
                check(img->write(offset, data), name + "write (" + img->error() + ")");
            }
            if (pick == 5) {
                std::vector<u8> got(bytes);
                check(img->read(offset, got) && got == want.bytes(offset, bytes), name + "a read while they go on");
            }
        }
        {
            const std::lock_guard<std::mutex> hold(lock);
            stop = true;
        }
        writer.join();
        check(!failed, name + "no write-back failed (" + img->error() + ")");
        check(epochs > 5, name + "several were written out (" + std::to_string(epochs) + ")");
        check(img->close(), name + "closes");
        img.reset();
        opened_image o = open_memory(state->durable, memory_options());
        if (!check(o.img != nullptr, name + "reopens (" + o.error + ")")) return;
        check(disk_is(*o.img, ~0u, want), name + "the disk");
        const qcow2::check_report report = o.img->check();
        check(report.clean(), name + "clean, no leaks (" + describe(report) + ")");
    }
}

void targeted() {
    // A read-only image refuses writes; a corrupt one refuses to open writable.
    synth_spec plain;
    plain.size = 1 << 20;
    plain.clusters = {{0, SK_data, 1}, {3, SK_compressed, 2}};
    const synth_image b = build_image(plain);
    opened_image ro = open_memory(b.image, memory_options());
    std::vector<u8> one(512, 1);
    check(ro.img && !ro.img->write(0, one) && !ro.img->create_snapshot({"x"}), "a read-only image refuses changes");
    std::vector<u8> corrupt = b.image;
    put_be(&corrupt[72], qcow2::INCOMPAT_corrupt, 8);
    std::string error;
    check(!open_state(state_of(corrupt), writer_options(nullptr), error) && error.find("corrupt") != std::string::npos,
          "a corrupt image will not open writable (" + error + ")");

    // A compressed cluster rewritten moves to a cluster of its own; the compressed one is freed and
    // punched.
    auto st = state_of(b.image);
    auto img = open_state(st, writer_options(nullptr), error);
    if (!check(img != nullptr, "plain opens writable")) return;
    const u64 compressed_host = b.hosts.at(3);
    check(img->write(3 * 65536 + 100, one) && img->flush(), "a write into a compressed cluster");
    u64 value = 1;
    check(img->refcount(compressed_host / 65536, value) && value == 0, "the compressed cluster's host is free");
    check(std::all_of(st->current.begin() + static_cast<std::ptrdiff_t>(compressed_host),
                      st->current.begin() + static_cast<std::ptrdiff_t>(compressed_host + 4096),
                      [](u8 v) { return v == 0; }),
          "the freed cluster is punched");
    std::vector<u8> want = b.expected;
    std::memcpy(&want[3 * 65536 + 100], one.data(), one.size());
    std::vector<u8> got(want.size());
    check(img->read(0, got) && got == want, "the rewritten compressed cluster reads");
    check(img->check().clean(), "clean after the compressed rewrite");
    // write_tables() puts the table changes in the file in order, not durable; flush() makes them so.
    const std::vector<u8> durable = st->durable;
    check(img->write(12 * 65536, one) && img->write_tables(), "write_tables after an allocating write");
    check(st->durable == durable && st->barriers > 0, "write_tables orders the change without making it durable");
    opened_image ordered = open_memory(st->power_loss_all(), memory_options());
    std::vector<u8> seen(one.size());
    check(ordered.img && ordered.img->read(12 * 65536, seen) && seen == one, "the tables it wrote find the write");
    check(img->flush() && st->durable == st->current && st->pending.empty(), "flush makes it durable");
    // A failed write leaves the image refusing changes.
    st->fail_write = st->writes + 1;
    check(!img->write(10 * 65536, one), "a failed file write fails the write");
    st->fail_write = 0;
    check(!img->write(0, one) && !img->flush(), "after a failed write the image refuses changes");
    img.reset();

    // A dirty image gets new refcounts before its first write; the dirty bit goes.
    synth_spec lazy = plain;
    lazy.snapshot = true;
    lazy.compatible = qcow2::COMPAT_lazy_refcounts;
    lazy.incompatible = qcow2::INCOMPAT_dirty;
    synth_image dirty = build_image(lazy);
    put_be(&dirty.image[dirty.refcount_block + (dirty.hosts.at(0) / 65536) * 2], 0, 2);
    std::vector<u8> extra(65536 * 3, 0);
    dirty.image.insert(dirty.image.end(), extra.begin(), extra.end());
    put_be(&dirty.image[dirty.refcount_block + (dirty.image.size() / 65536 - 1) * 2], 5, 2);
    opened_image before = open_memory(dirty.image, memory_options());
    const qcow2::check_report stale = before.img ? before.img->check() : qcow2::check_report{};
    check(stale.corruptions && stale.leaks, "the dirty image's refcounts are stale (" + describe(stale) + ")");
    st = state_of(dirty.image);
    img = open_state(st, writer_options(nullptr), error);
    if (check(img != nullptr, "the dirty image opens writable (" + error + ")")) {
        check(img->write(65536 * 2, one) && img->flush(), "the dirty image is written");
        check(!img->dirty(), "the dirty bit is cleared");
        check(img->check().clean(), "clean after the refcount rebuild (" + describe(img->check()) + ")");
        std::vector<u8> live(lazy.size);
        std::vector<u8> expect = dirty.expected;
        std::memcpy(&expect[65536 * 2], one.data(), one.size());
        check(img->read(0, live) && live == expect, "the dirty image's disk after the rebuild");
        check(img->snapshots().size() == 1, "the dirty image keeps its snapshot");
    }
    img.reset();

    // Unknown autoclear bits (and the bitmaps bit) are cleared before the first write.
    std::vector<u8> marked = b.image;
    put_be(&marked[88], 0xf0ull | qcow2::AUTOCLEAR_bitmaps, 8);
    st = state_of(marked);
    img = open_state(st, writer_options(nullptr), error);
    check(img && img->write(0, one) && img->flush() && get_be(&st->durable[88], 8) == 0,
          "autoclear bits cleared by the first write");
    img.reset();

    // A 1-bit-refcount image takes no snapshot, and stays writable.
    synth_spec narrow = plain;
    narrow.refcount_order = 0;
    narrow.cluster_bits = 12;
    st = state_of(build_image(narrow).image);
    img = open_state(st, writer_options(nullptr), error);
    if (check(img != nullptr, "1-bit image opens writable")) {
        check(!img->create_snapshot({"x"}) && img->error().find("overflow") != std::string::npos,
              "1-bit refcounts refuse a snapshot (" + img->error() + ")");
        check(img->write(0, one) && img->flush() && img->check().clean(), "and stay writable");
    }
    img.reset();

    // Snapshot fields as qemu writes them: a numeric id, no VM state, 24 bytes of extra data.
    st = state_of(b.image);
    img = open_state(st, writer_options(nullptr), error);
    if (check(img != nullptr, "opens to snapshot")) {
        check(img->create_snapshot({"first", 1'700'000'001, 123, 456}) && img->create_snapshot({"second"}),
              "two snapshots");
        const auto &list = img->snapshots();
        check(list.size() == 2 && list[0].id == "1" && list[1].id == "2" && list[0].vm_state_size == 0 &&
                  list[0].extra_data_size == 24 && list[0].disk_size == img->size() && list[0].icount == ~0ull &&
                  list[0].date_sec == 1'700'000'001 && list[0].date_nsec == 123 && list[0].vm_clock_nsec == 456,
              "snapshot fields");
        check(img->delete_snapshot(0) && img->create_snapshot({"third"}) && img->snapshots()[1].id == "3",
              "ids keep counting past a deleted one");
        check(img->close() && open_memory(st->durable, memory_options()).img->check().clean(), "clean after them");
    }
    img.reset();

    // Every refcount width writes, reopens and checks clean.
    for (u32 order = 0; order <= 6; ++order) {
        synth_spec w = plain;
        w.cluster_bits = 12;
        w.refcount_order = order;
        st = state_of(build_image(w).image);
        img = open_state(st, writer_options(nullptr), error);
        if (!check(img != nullptr, "width " + std::to_string(1u << order) + " opens")) continue;
        std::mt19937_64 random(order);
        for (u32 n = 0; n < 60; ++n) {
            const u64 at = random() % (w.size - 9000);
            check(img->write(at, pattern_bytes(n, at, 1 + random() % 9000)), "width write");
        }
        if (order) check(img->create_snapshot({"w"}), "width snapshot");
        check(img->write(0, one), "width write after the snapshot");
        check(img->close(), "width closes");
        opened_image o = open_memory(st->durable, memory_options());
        check(o.img && o.img->check().clean(), "refcount width " + std::to_string(1u << order) + " checks clean");
    }

    // A data file is written at the guest's offsets.
    synth_spec df = plain;
    df.data_file = "data.raw";
    df.clusters = {{0, SK_data, 1}, {4, SK_data, 2}};
    const synth_image bd = build_image(df);
    shared_files files{{"data.raw", state_of(bd.data_file)}};
    st = state_of(bd.image);
    img = open_state(st, writer_options(&files), error);
    if (check(img != nullptr, "data file image opens writable (" + error + ")")) {
        std::vector<u8> expect = bd.expected;
        const std::vector<u8> data = pattern_bytes(5, 70000, 200000);
        std::memcpy(&expect[70000], data.data(), data.size());
        check(img->write(70000, data) && img->close(), "data file writes");
        check(!img->create_snapshot({"x"}), "a data file image takes no snapshot");
        memory_files back{{"data.raw", files["data.raw"]->durable}};
        opened_image o = open_memory(st->durable, memory_options(&back));
        std::vector<u8> live(df.size);
        check(o.img && o.img->read(0, live) && live == expect, "the data file image reads back");
        check(std::equal(data.begin(), data.end(), files["data.raw"]->durable.begin() + 70000), "data at guest offsets");
        check(o.img && o.img->check().clean(), "data file image checks clean");
    }

    // Discarded clusters read as zeros; those nothing else holds are freed, and the file ends at its last
    // used cluster after the flush. A snapshot keeps its clusters (and its disk) until it is deleted.
    synth_spec roomy = plain;
    roomy.size = 8 << 20;
    st = state_of(build_image(roomy).image);
    img = open_state(st, writer_options(nullptr), error);
    if (check(img != nullptr, "discard: opens writable (" + error + ")")) {
        const u64 c = 65536;
        const std::vector<u8> data = pattern_bytes(3, 0, 40 * c);
        check(img->write(10 * c, data) && img->flush(), "discard: 40 clusters written");
        const u64 grown = st->current.size();
        check(img->discard(10 * c + 1, 40 * c - 1) && img->flush(), "discard: all but a byte of them discarded");
        std::vector<u8> back(40 * c);
        check(img->read(10 * c, back) && std::equal(back.begin(), back.begin() + c, data.begin()) &&
                  std::all_of(back.begin() + c, back.end(), [](u8 v) { return v == 0; }),
              "discard: the partly covered cluster kept, the rest read as zeros");
        check(st->current.size() == grown - 39 * c, "discard: the file shrank by the 39 freed clusters (" +
                                                        std::to_string(grown) + " -> " +
                                                        std::to_string(st->current.size()) + ")");
        check(img->check().clean(), "discard: clean (" + describe(img->check()) + ")");
        const u64 before_reuse = st->current.size();
        check(img->write(80 * c, pattern_bytes(5, 0, c)) && img->flush() && st->current.size() == before_reuse + c,
              "discard: a write after it grows the file by its one cluster");
        const std::vector<u8> kept = pattern_bytes(4, 0, 4 * c);
        check(img->write(60 * c, kept) && img->create_snapshot({"keep"}), "discard: written, then a snapshot");
        const u64 with_snapshot = st->current.size();
        check(img->discard(60 * c, 4 * c) && img->flush(), "discard: the snapshot's clusters discarded");
        std::vector<u8> live(4 * c), held(4 * c);
        check(img->read(60 * c, live) && std::all_of(live.begin(), live.end(), [](u8 v) { return v == 0; }),
              "discard: the live disk reads zeros");
        check(img->read_snapshot(0, 60 * c, held) && held == kept, "discard: the snapshot reads what it held");
        check(st->current.size() >= with_snapshot, "discard: the snapshot's clusters stay in the file");
        check(img->check().clean(), "discard: clean with the snapshot (" + describe(img->check()) + ")");
        check(img->delete_snapshot(0) && img->flush(), "discard: the snapshot deleted");
        const u64 after_delete = st->current.size();
        check(img->write(100 * c, pattern_bytes(6, 0, 4 * c)) && img->flush() && st->current.size() <= after_delete,
              "discard: the snapshot's freed clusters take four new ones without the file growing");
        check(img->close(), "discard: closes");
        opened_image o = open_memory(st->durable, memory_options());
        check(o.img && o.img->check().clean(), "discard: clean after reopening");
    }
    img.reset();
}

// New images (qcow2::create): empty disks of their sizes, written and checked; and what create refuses.
void creating() {
    const u64 sizes[] = {512, 1 << 20, 1000000000, 8ull << 30, 5ull << 40};
    for (const u64 size : sizes) {
        const std::string label = "create " + std::to_string(size) + ": ";
        auto st = state_of({});
        fault_file file(st);
        std::string error;
        if (!check(qcow2::create(file, size, error), label + "made (" + error + ")")) continue;
        check(st->durable == st->current && st->pending.empty(), label + "durable");
        auto img = open_state(st, writer_options(nullptr), error);
        if (!check(img != nullptr, label + "opens writable (" + error + ")")) continue;
        check(img->size() == size && img->info().version == 3 && img->layout().cluster_size == 65536 &&
                  img->layout().refcount_bits == 16 && !img->info().compatible_features &&
                  !img->info().incompatible_features && img->snapshots().empty(),
              label + "v3, 64 KiB clusters, 16-bit refcounts, no lazy refcounts");
        check(img->check().clean(), label + "checks clean (" + describe(img->check()) + ")");
        // Every cluster of the disk unallocated: its start, middle and end read as zeros.
        disk_model model;
        model.size = size;
        const u64 window = std::min<u64>(size, 1 << 20);
        std::vector<u8> got(window);
        check(img->read(0, got) && got == std::vector<u8>(window, 0) && img->read(size - window, got) &&
                  got == std::vector<u8>(window, 0) && img->read(size / 2 / 512 * 512, std::span(got).first(512)) &&
                  std::all_of(got.begin(), got.begin() + 512, [](u8 v) { return v == 0; }),
              label + "reads as zeros");
        // A pattern at the start, across an L2 table's reach (512 MiB) where the disk has one, and at
        // the end.
        std::vector<std::pair<u64, u64>> pieces{{0, std::min<u64>(size, 3 * 65536 + 1000)}};
        if (size > (1ull << 29) + 70000) pieces.push_back({(1ull << 29) - 70000, 140000});
        pieces.push_back({size - std::min<u64>(size, 4096), std::min<u64>(size, 4096)});
        bool written = true;
        for (const auto &[offset, bytes] : pieces) {
            const std::vector<u8> data = pattern_bytes(size, offset, bytes);
            written &= img->write(offset, data);
            model.write(offset, data);
        }
        check(written && img->close(), label + "a pattern written and the image closed");
        img.reset();
        opened_image back = open_memory(st->durable, memory_options());
        if (!check(back.img != nullptr, label + "reopens (" + back.error + ")")) continue;
        bool same = true;
        for (const auto &[offset, bytes] : pieces) {
            std::vector<u8> read(bytes);
            same &= back.img->read(offset, read) && read == model.bytes(offset, bytes);
        }
        check(same, label + "the pattern reads back");
        check(back.img->check().clean(), label + "checks clean after the writes");
    }

    std::string error;
    auto st = state_of({});
    fault_file file(st);
    check(!qcow2::create(file, 0, error) && !qcow2::create(file, 1000, error) && st->current.empty(),
          "create: a size of no sectors or of part of one is refused, the file untouched");
    check(!qcow2::create(file, 1ull << 62, error) && st->current.empty(),
          "create: a disk past the largest L1 table is refused (" + error + ")");
    auto used = state_of(std::vector<u8>(512, 1));
    fault_file nonempty(used);
    check(!qcow2::create(nonempty, 1 << 20, error) && used->current == std::vector<u8>(512, 1),
          "create: a file that is not empty is refused, untouched");
    for (u64 fault = 1; fault <= 3; ++fault) {
        auto failing = state_of({});
        failing->fail_write = fault;
        fault_file broken(failing);
        check(!qcow2::create(broken, 1 << 20, error) && !error.empty(),
              "create: write " + std::to_string(fault) + " failing fails it");
    }
    auto unflushed = state_of({});
    unflushed->fail_flush = 1;
    fault_file no_flush(unflushed);
    check(!qcow2::create(no_flush, 1 << 20, error), "create: a failed flush fails it");
}

} // namespace

int run_write(bool long_run) {
    // A single crash sequence, for a closer look: QCOW2_WRITE_ONLY (a base's name, in part),
    // QCOW2_WRITE_SEED and QCOW2_WRITE_OPS.
    if (const char *only = std::getenv("QCOW2_WRITE_ONLY")) {
        const char *seed_text = std::getenv("QCOW2_WRITE_SEED");
        const char *ops_text = std::getenv("QCOW2_WRITE_OPS");
        const u64 seed = seed_text ? std::strtoull(seed_text, nullptr, 10) : 7;
        const u32 ops = ops_text ? static_cast<u32>(std::strtoul(ops_text, nullptr, 10)) : 14;
        for (const BASE &b : bases()) {
            if (b.name.find(only) != std::string::npos) crash_sequence(b, seed, ops, true, 0);
        }
        std::printf("qcow2 write checks=%" PRIu64 " failures=%" PRIu64 "\n", totals.checks, totals.failures);
        return totals.failures ? 1 : 0;
    }
    targeted();
    failed_epoch();
    reused_cluster();
    flushed_epoch();
    threaded_epochs();
    creating();
    const std::vector<BASE> all = bases();
    const u32 sequences = long_run ? 40 : 3;
    for (const BASE &b : all) {
        for (u64 seed = 1; seed <= sequences; ++seed) {
            run_sequence(b, seed, long_run ? 80 : 40, 1 << 20);
            run_sequence(b, seed + 1000, long_run ? 60 : 25, 1);
            run_sequence(b, seed + 2000, long_run ? 120 : 60, 1 << 20, true);
            run_sequence(b, seed + 3000, long_run ? 90 : 40, 1, true);
        }
    }
    for (const BASE &b : all) {
        if (!b.crash) continue;
        crash_sequence(b, 7, long_run ? 14 : 6, true, 0);
        crash_sequence(b, 9, long_run ? 20 : 12, true, 0, true);
        if (long_run) {
            for (u64 seed = 100; seed < 140; ++seed) crash_sequence(b, seed, 30, false, 20);
            for (u64 seed = 200; seed < 240; ++seed) crash_sequence(b, seed, 40, false, 20, true);
            crash_sequence(b, 8, 12, true, 0);
        }
    }
    std::printf("qcow2 write checks=%" PRIu64 " failures=%" PRIu64 "\n", totals.checks, totals.failures);
    return totals.failures ? 1 : 0;
}

} // namespace qcow2_test
