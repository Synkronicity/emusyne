#include "ram_write_log.h"
#include <algorithm>

namespace jsm {
namespace {
union immortal {
    ram_write_log log;
    constexpr immortal() : log() {}
    ~immortal() {}
};
constinit immortal storage;
}
constinit ram_write_log &g_ram_write_log = storage.log;

namespace {
constexpr uint8_t cool_streak = 4;
constexpr uint32_t near_sessions = 2, cool_sessions = 512;
}

void ram_write_log::attach(const uint8_t *at, size_t bytes, host_log log) {
    base = at;
    pages = bytes >> 12;
    words = (pages + 63) / 64;
    marks = std::make_unique<std::atomic<uint64_t>[]>(pages);
    for (size_t n = 0; n < pages; ++n) marks[n].store(0, std::memory_order_relaxed);
    watched.assign(words, 0);
    fetched.assign(words, 0);
    to_rearm.assign(words, 0);
    last_dirty.assign(pages, 0);
    cool_until.assign(pages, 0);
    streak.assign(pages, 0);
    host = log;
}

void ram_write_log::detach() {
    host = {};
    open = false;
}

bool ram_write_log::range(const uint8_t *p, size_t bytes, size_t &first, size_t &last) const {
    if (!bytes || p < base || static_cast<size_t>(p - base) >= (pages << 12) ||
        bytes > (pages << 12) - static_cast<size_t>(p - base))
        return false;
    first = static_cast<size_t>(p - base) >> 12;
    last = (static_cast<size_t>(p - base) + bytes - 1) >> 12;
    return true;
}

void ram_write_log::raise(size_t page, uint64_t value) {
    uint64_t was = marks[page].load(std::memory_order_relaxed);
    while (was < value && !marks[page].compare_exchange_weak(was, value, std::memory_order_release,
                                                             std::memory_order_relaxed)) {}
}

void ram_write_log::begin_session() {
    if (!active()) return;
    open = true;
    ++sessions;
    ++session_index;
    bool all = false;
    if (!host.fetch(host.context, fetched.data(), pages, &all)) {
        all = true;
        std::fill(fetched.begin(), fetched.end(), 0);
    }
    const uint64_t now = stamp();
    if (all)
        for (size_t w = 0; w < words; ++w)
            for (uint64_t left = watched[w]; left; left &= left - 1)
                raise(w * 64 + static_cast<size_t>(__builtin_ctzll(left)), now);
    for (size_t w = 0; w < words; ++w) {
        uint64_t dirty = fetched[w] & watched[w];
        if (!dirty) continue;
        watched[w] &= ~dirty;
        for (; dirty; dirty &= dirty - 1) {
            const size_t page = w * 64 + static_cast<size_t>(__builtin_ctzll(dirty));
            raise(page, now);
            ++folded;
            streak[page] = session_index - last_dirty[page] <= near_sessions ? static_cast<uint8_t>(streak[page] + 1) : static_cast<uint8_t>(1);
            last_dirty[page] = session_index;
            if (streak[page] >= cool_streak) {
                cool_until[page] = session_index + cool_sessions;
                streak[page] = 0;
                ++cooled;
            }
        }
    }
}

void ram_write_log::end_session() {
    if (!active()) return;
    bool any = false;
    for (uint64_t w : to_rearm) any |= w != 0;
    if (any && !host.rearm(host.context, to_rearm.data(), pages)) {
        for (size_t w = 0; w < words; ++w) watched[w] &= ~to_rearm[w];
    } else if (any && host.armed_marks) {
        // Armed now (and in effect: rearm settles): what was read of these pages was read unarmed, and is not
        // trusted (the next read hashes again, after this stamp). A store caught since rearm armed it left
        // "written": kept.
        const uint64_t now = stamp();
        for (size_t w = 0; w < words; ++w)
            for (uint64_t left = to_rearm[w]; left; left &= left - 1) {
                uint64_t was = UNARMED;
                marks[w * 64 + static_cast<size_t>(__builtin_ctzll(left))].compare_exchange_strong(was, now, std::memory_order_acq_rel);
            }
    }
    std::fill(to_rearm.begin(), to_rearm.end(), 0);
    open = false;
}

void ram_write_log::watch(const uint8_t *p, size_t bytes) {
    size_t first, last;
    if (!open || !range(p, bytes, first, last)) return;
    uint64_t now = 0;
    for (size_t page = first; page <= last; ++page) {
        const uint64_t bit = uint64_t{1} << (page & 63);
        if (watched[page >> 6] & bit) continue;
        if (static_cast<int32_t>(session_index - cool_until[page]) < 0) continue;
        if (!now) now = stamp();
        watched[page >> 6] |= bit;
        to_rearm[page >> 6] |= bit;
        if (host.armed_marks) {
            // Not trusted until end_session arms it (a store caught meanwhile stays "written").
            uint64_t was = marks[page].load(std::memory_order_acquire);
            while (was != WRITTEN && was != UNARMED &&
                   !marks[page].compare_exchange_weak(was, UNARMED, std::memory_order_acq_rel)) {}
        } else {
            raise(page, now);
        }
    }
}

bool ram_write_log::unwritten(const uint8_t *p, size_t bytes, uint64_t since) const {
    size_t first, last;
    if (!open || !since || !range(p, bytes, first, last)) return false;
    for (size_t page = first; page <= last; ++page) {
        if (!((watched[page >> 6] >> (page & 63)) & 1)) return false;
        if (marks[page].load(std::memory_order_acquire) > since) return false;
    }
    return true;
}

void ram_write_log::note(const uint8_t *p, size_t bytes) {
    size_t first, last;
    if (!active() || !range(p, bytes, first, last)) return;
    const uint64_t now = stamp();
    for (size_t page = first; page <= last; ++page) raise(page, now);
}

ram_write_log::stats_t ram_write_log::stats() const {
    uint64_t count = 0;
    for (uint64_t w : watched) count += static_cast<uint64_t>(__builtin_popcountll(w));
    return {sessions, folded, cooled, count};
}
}
