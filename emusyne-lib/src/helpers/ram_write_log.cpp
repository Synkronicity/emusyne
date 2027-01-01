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
// Armed marks (the 360's): a page caught written twice within 64 sessions is cooled. Its re-arming is where the
// write log is weakest: Far Cry 3's checks saw a few stores to busy pages (lists of pointers, flags) go uncaught
// just after a re-arm, followed at once by a caught one. Busy pages are left hashed each read; pages written once
// (Civilization Revolution's textures, at load) are trusted again.
constexpr uint8_t cool_streak_armed = 2;
constexpr uint32_t near_sessions_armed = 64;
// But a page read so much while it is not trusted (cooling, or not armed till the session's end) is watched and armed there and
// then: each of those reads hashed its whole region again. Tomb Raider's ridge, some 48 sessions a second: 512 of cooling are ten
// seconds, a 24 KB texture was hashed some 300 times a picture and 3.9 GB of every 4 the command processor hashed was so, 28% of
// its time; an arming and the store it catches are microseconds.
// By what the reads cost, not their number: a read not trusted costs its bytes hashed and about a page's worth more (the
// lookup, the bytes brought into the cache), and one page of it not trusted has all of it hashed, so each read counts all its
// bytes and 4,096 against every such page. Eight reads of one whole page arm it; two of a 45 KB texture do. Counted since the
// page cooled or was last armed, over as many sessions as that takes: within one session alone, a page cooled for 16,384
// sessions that had turned static (a level's memory given to another) was hashed for all of them, some five minutes, unless
// enough was read of it in one.
constexpr uint32_t read_cost = 4096, read_most = 1u << 20, asked_enough = 8 * (4096 + read_cost);
// Armed marks: an arming costs its edit of the tables, the other CPUs' flushes and, when a store ends it, that store's fault.
// It has paid once the reads vouched for on its word would have cost as much (paid_enough, by the same count: 32 reads of one
// whole page, six of a 45 KB texture, 64 of a few dozen bytes); one that a store ends before then bought less than it cost. Two such running and the
// page cools, twice as long each time it is armed again without paying (512 sessions, 1,024 ... 16,384), and its early arming
// (asked_enough) takes twice as much each time (64 KB ... 64 MB): in the end an arming that does not pay is rare beside what
// is hashed between. One that pays starts the page afresh.
// Far Cry 3 fills a pool of 128 KB vertex buffers in turn, each drawn from once and filled again a second or so later: too
// far apart for the streak, every page of every one was armed and caught each time round, 4,850 times a second (Steam Deck,
// its cage scene). Rise of the Tomb Raider's ridge rewrites part of a 45 KB texture a few times a picture and reads it 300
// times: there an arming pays, by the whole read each one saves (counted by the page's own bytes of each read, it never did,
// and the texture was hashed 32,000 times a second).
constexpr uint32_t paid_enough = 32 * (4096 + read_cost);
constexpr uint8_t idle_arms_enough = 2, cool_level_most = 10, cool_shift_most = 5;
}

void ram_write_log::attach(const uint8_t *at, size_t bytes, host_log log) {
    base = at;
    pages = bytes >> 12;
    words = (pages + 63) / 64;
    marks = std::make_unique<std::atomic<uint64_t>[]>(pages);
    for (size_t n = 0; n < pages; ++n) marks[n].store(0, std::memory_order_relaxed);
    for (auto *h : {&last_noted, &last_folded, &last_armed, &last_stored}) {
        *h = std::make_unique<std::atomic<uint64_t>[]>(pages);
        for (size_t n = 0; n < pages; ++n) (*h)[n].store(0, std::memory_order_relaxed);
    }
    watched.assign(words, 0);
    fetched.assign(words, 0);
    to_rearm.assign(words, 0);
    last_dirty.assign(pages, 0);
    cool_until.assign(pages, 0);
    streak.assign(pages, 0);
    asked.assign(pages, 0);
    vouched.assign(pages, 0);
    idle_arms.assign(pages, 0);
    cool_level.assign(pages, 0);
    areas = std::make_unique<std::atomic<uint64_t>[]>((pages >> AREA_LOG2) + 1);
    host = log;
    changed_whole.fetch_add(uint64_t{1} << 40, std::memory_order_acq_rel); // (past any sum with the areas' counts before, now 0)
    change_all();
}

void ram_write_log::detach() {
    host = {};
    open = false;
    change_all();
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
    // The pages the host armed since the last session (a host that arms later): before the stores it caught are folded
    // in, so that one caught on a page armed since stays "written".
    if (host.armed_since && host.armed_since(host.context, fetched.data(), pages)) armed(fetched.data());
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
    bool any = all;
    for (size_t w = 0; w < words; ++w) {
        uint64_t dirty = fetched[w] & watched[w];
        if (!dirty) continue;
        any = true;
        watched[w] &= ~dirty;
        for (; dirty; dirty &= dirty - 1) {
            const size_t page = w * 64 + static_cast<size_t>(__builtin_ctzll(dirty));
            // Armed marks: the store caught on it ("written", above every stamp) is folded in now, its page
            // unwatched until a read watches and end_session arms it again. Raised, the mark stayed "written"
            // for good: a page once stored to was never trusted again, and Civilization Revolution hashed
            // its textures ~60,000 times a second (half the command processor's time).
            if (host.armed_marks)
                marks[page].store(now, std::memory_order_release);
            else
                raise(page, now);
            last_folded[page].store(now, std::memory_order_relaxed);
            change_at(page);
            ++folded;
            const uint32_t near = host.armed_marks ? near_sessions_armed : near_sessions;
            const uint8_t needed = host.armed_marks ? cool_streak_armed : cool_streak;
            streak[page] = (!host.armed_marks || last_dirty[page]) && session_index - last_dirty[page] <= near ? static_cast<uint8_t>(streak[page] + 1) : static_cast<uint8_t>(1);
            last_dirty[page] = session_index;
            // Armed marks: the arming this store ended, paid for or not.
            bool idle = false;
            if (host.armed_marks) {
                if (vouched[page] >= paid_enough) idle_arms[page] = 0, cool_level[page] = 0;
                else if (idle_arms[page] < idle_arms_enough) ++idle_arms[page];
                vouched[page] = 0;
                idle = idle_arms[page] >= idle_arms_enough;
            }
            if (idle) {
                // (One more for nothing after this cooling cools it again, for twice as long.)
                cool_until[page] = session_index + (cool_sessions << std::min(cool_level[page], cool_shift_most));
                if (cool_level[page] < cool_level_most) ++cool_level[page];
                idle_arms[page] = idle_arms_enough - 1;
                streak[page] = 0;
                asked[page] = 0;
                ++cooled, ++cooled_idle;
            } else if (streak[page] >= needed) {
                cool_until[page] = session_index + cool_sessions;
                streak[page] = 0;
                asked[page] = 0;
                ++cooled;
            }
        }
    }
    if (all) change_all();
    else if (any) changed.fetch_add(1, std::memory_order_acq_rel);
}

void ram_write_log::end_session() {
    if (!active()) return;
    arm();
    open = false;
}

// The pages watched since the last arming, armed and in effect.
void ram_write_log::arm() {
    bool any = false;
    for (uint64_t w : to_rearm) any |= w != 0;
    if (any && !host.rearm(host.context, to_rearm.data(), pages)) {
        for (size_t w = 0; w < words; ++w) watched[w] &= ~to_rearm[w];
        change_all();
    } else if (any && host.armed_marks && !host.armed_since) {
        // Armed now (and in effect: rearm settles): what was read of these pages was read unarmed, and is not
        // trusted (the next read hashes again, after this stamp). A store caught since rearm armed it left
        // "written": kept.
        armed(to_rearm.data());
    }
    std::fill(to_rearm.begin(), to_rearm.end(), 0);
}

void ram_write_log::armed(const uint64_t *bits) {
    const uint64_t now = stamp();
    for (size_t w = 0; w < words; ++w)
        for (uint64_t left = bits[w]; left; left &= left - 1) {
            uint64_t was = UNARMED;
            const size_t page = w * 64 + static_cast<size_t>(__builtin_ctzll(left));
            marks[page].compare_exchange_strong(was, now, std::memory_order_acq_rel);
            last_armed[page].store(now, std::memory_order_relaxed);
            vouched[page] = 0;
            asked[page] = 0;
        }
}

void ram_write_log::watch(const uint8_t *p, size_t bytes) {
    size_t first, last;
    if (!open || !range(p, bytes, first, last)) return;
    uint64_t now = 0;
    bool at_once = false;
    const uint32_t worth = static_cast<uint32_t>(std::min<size_t>(bytes, read_most)) + read_cost; // (what this read costs, hashed)
    for (size_t page = first; page <= last; ++page) {
        const uint64_t bit = uint64_t{1} << (page & 63);
        const bool cooling = !(watched[page >> 6] & bit) && static_cast<int32_t>(session_index - cool_until[page]) < 0;
        if (host.armed_marks && (cooling || (to_rearm[page >> 6] & bit))) {
            const uint32_t enough = asked_enough << cool_level[page];
            if (asked[page] < enough && (asked[page] += worth) >= enough) at_once = true, cool_until[page] = session_index;
        }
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
    if (at_once) ++armed_early, arm();
}

bool ram_write_log::unwritten(const uint8_t *p, size_t bytes, uint64_t since) const {
    size_t first, last;
    if (!open || !since || !range(p, bytes, first, last)) return false;
    for (size_t page = first; page <= last; ++page) {
        if (!((watched[page >> 6] >> (page & 63)) & 1)) return false;
        if (marks[page].load(std::memory_order_acquire) > since) return false;
    }
    if (host.armed_marks) {
        // What the read would have cost, to each of its pages' counts (held at the top): any one of them not trusted had it hashed.
        const uint32_t worth = static_cast<uint32_t>(std::min<size_t>(bytes, read_most)) + read_cost;
        for (size_t page = first; page <= last; ++page) {
            uint32_t &v = vouched[page];
            v = v > UINT32_MAX - worth ? UINT32_MAX : v + worth;
        }
    }
    return true;
}

int ram_write_log::untrusted_why(const uint8_t *p, size_t bytes, uint64_t since) const {
    size_t first, last;
    if (!open || !since || !range(p, bytes, first, last)) return 1;
    int why = 0;
    for (size_t page = first; page <= last; ++page) {
        int w = 0;
        if (!((watched[page >> 6] >> (page & 63)) & 1))
            w = static_cast<int32_t>(session_index - cool_until[page]) < 0 ? 2 : 3;
        else if (const uint64_t m = marks[page].load(std::memory_order_acquire); m == UNARMED)
            w = 4;
        else if (m == WRITTEN)
            w = 5;
        else if (m > since)
            w = 6;
        if (w && (!why || w < why)) why = w;
    }
    return why;
}

void ram_write_log::note(const uint8_t *p, size_t bytes) {
    size_t first, last;
    if (!active() || !range(p, bytes, first, last)) return;
    const uint64_t now = stamp();
    for (size_t page = first; page <= last; ++page) {
        raise(page, now);
        last_noted[page].store(now, std::memory_order_relaxed);
        change_at(page);
    }
    changed.fetch_add(1, std::memory_order_acq_rel);
}

ram_write_log::page_history ram_write_log::history(const uint8_t *p) const {
    size_t first, last;
    if (!range(p, 1, first, last)) return {};
    return {last_noted[first].load(std::memory_order_relaxed), last_folded[first].load(std::memory_order_relaxed),
            last_armed[first].load(std::memory_order_relaxed), last_stored[first].load(std::memory_order_relaxed),
            marks[first].load(std::memory_order_relaxed), last_dirty[first], session_index};
}

ram_write_log::stats_t ram_write_log::stats() const {
    uint64_t count = 0;
    for (uint64_t w : watched) count += static_cast<uint64_t>(__builtin_popcountll(w));
    return {sessions, folded, cooled, count, armed_early, cooled_idle};
}
}
