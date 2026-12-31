// The RAM write log's armed marks (helpers/ram_write_log.h): which reads of a page not trusted have it armed there and then.
// A host of its own: nothing is protected, a "store" is the test calling stored().
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <vector>

#include "helpers/ram_write_log.h"

namespace {
int failures = 0;
void check(bool ok, const char *what) {
    if (ok) return;
    ++failures;
    std::printf("FAIL: %s\n", what);
}

struct host {
    std::vector<uint64_t> written = std::vector<uint64_t>(4);
    unsigned rearms = 0, armed_pages = 0;
    // A host that arms later (attach_later): the pages rearm was given, and those armed since the log last asked.
    std::vector<uint64_t> wanted = std::vector<uint64_t>(4), in_effect = std::vector<uint64_t>(4);
    void arm_wanted() {
        for (size_t w = 0; w < wanted.size(); ++w) in_effect[w] |= wanted[w], written[w] &= ~wanted[w], wanted[w] = 0;
    }
} h;

constexpr size_t PAGES = 256;
std::vector<uint8_t> ram(PAGES << 12);
jsm::ram_write_log &log = jsm::g_ram_write_log;

void attach() {
    h = {};
    log.detach();
    log.attach(ram.data(), ram.size(),
               {&h,
                [](void *c, uint64_t *bits, size_t pages, bool *all) {
                    auto &m = *static_cast<host *>(c);
                    *all = false;
                    std::memcpy(bits, m.written.data(), (pages + 63) / 64 * 8);
                    return true;
                },
                [](void *c, const uint64_t *bits, size_t pages) {
                    auto &m = *static_cast<host *>(c);
                    ++m.rearms;
                    for (size_t w = 0; w < (pages + 63) / 64; ++w) m.armed_pages += static_cast<unsigned>(__builtin_popcountll(bits[w])), m.written[w] &= ~bits[w];
                    return true;
                },
                true});
}
// A host that only takes the pages at rearm and arms them when the test says (host_log::armed_since).
void attach_later() {
    h = {};
    log.detach();
    log.attach(ram.data(), ram.size(),
               {&h,
                [](void *c, uint64_t *bits, size_t pages, bool *all) {
                    auto &m = *static_cast<host *>(c);
                    *all = false;
                    std::memcpy(bits, m.written.data(), (pages + 63) / 64 * 8);
                    return true;
                },
                [](void *c, const uint64_t *bits, size_t pages) {
                    auto &m = *static_cast<host *>(c);
                    ++m.rearms;
                    for (size_t w = 0; w < (pages + 63) / 64; ++w) m.wanted[w] |= bits[w];
                    return true;
                },
                true, false,
                [](void *c, uint64_t *bits, size_t pages) {
                    auto &m = *static_cast<host *>(c);
                    for (size_t w = 0; w < (pages + 63) / 64; ++w) bits[w] = m.in_effect[w], m.in_effect[w] = 0;
                    return true;
                }});
}
// The game stores to a page the log armed.
void store(size_t page) {
    h.written[page >> 6] |= uint64_t{1} << (page & 63);
    log.stored(page);
}
// A session in which `reads` reads of `bytes` at `at` each ask for a watch: the stamp of the last, and the rearms it made
// before its end.
unsigned session(size_t at, size_t bytes, unsigned reads, uint64_t *stamp = nullptr) {
    log.begin_session();
    const unsigned before = h.rearms;
    for (unsigned n = 0; n < reads; ++n) {
        log.watch(ram.data() + at, bytes);
        if (stamp) *stamp = log.stamp();
    }
    const unsigned during = h.rearms - before;
    log.end_session();
    return during;
}
// A page cooled by its streak: read, vouched for half a megabyte (its arming paid) and stored to, in two sessions near
// each other; then the session that folds the second store in.
void cool_by_streak(size_t at, size_t bytes, std::initializer_list<size_t> pages) {
    for (int n = 0; n < 2; ++n) {
        session(at, bytes, 1);
        log.begin_session();
        log.watch(ram.data() + at, bytes);
        const uint64_t stamp = log.stamp();
        check(log.unwritten(ram.data() + at, bytes, stamp), "(setting up: the read after the arming is vouched for)");
        for (size_t page : pages)
            for (int k = 0; k < 128; ++k) (void)log.unwritten(ram.data() + (page << 12), 4096, stamp);
        log.end_session();
        for (size_t page : pages) store(page);
    }
    session(at, bytes, 1);
}
} // namespace

int main() {
    // A page read and left alone: armed at the session's end, trusted in the next.
    attach();
    uint64_t stamp = 0;
    check(session(5 << 12, 4096, 1, &stamp) == 0 && h.rearms == 1 && h.armed_pages == 1, "a page read once is armed at its session's end");
    log.begin_session();
    check(!log.unwritten(ram.data() + (5 << 12), 4096, stamp), "what was read before the arming is not trusted");
    log.watch(ram.data() + (5 << 12), 4096);
    stamp = log.stamp();
    check(log.unwritten(ram.data() + (5 << 12), 4096, stamp), "read again while armed: trusted");
    store(5);
    check(!log.unwritten(ram.data() + (5 << 12), 4096, stamp), "a caught store: not trusted");
    log.end_session();

    // Written in two sessions near each other: the page cools. Whole-page reads in one session then arm it at the eighth.
    attach();
    cool_by_streak(7 << 12, 4096, {7});
    const unsigned armed = h.rearms;
    // (The session that folded the second store in read it once after it cooled: seven more whole reads to go.)
    check(session(7 << 12, 4096, 6) == 0 && h.rearms == armed, "six more whole reads of a cooling page: left alone");
    check(session(7 << 12, 4096, 1) == 1, "the eighth whole read since it cooled, in a later session, arms it there and then");

    // Small reads of a cooling page: by their bytes, eight times the page in all.
    attach();
    cool_by_streak(9 << 12, 64, {9});
    // Small reads: each counts its 64 bytes and a page's worth for the read, 4,160; sixteen reach the eight whole reads'
    // 65,536. (One read since it cooled already, in the session that folded the second store in.)
    check(session((9 << 12) + 128, 64, 7) == 0, "seven more reads of 64 bytes of a cooling page: left alone");
    check(session((9 << 12) + 128, 64, 7) == 0, "seven more in another session (fifteen in all): left alone");
    check(session((9 << 12) + 128, 64, 1) == 1, "the sixteenth since it cooled: armed");
    // Armed, the count begins again. Stored to before any read was vouched for, twice running (the early arming, then the
    // arming at the end of the session that folds that store in): it cools for that, and takes twice the bytes.
    store(9);
    session((9 << 12) + 128, 64, 1);
    store(9);
    session((9 << 12) + 128, 64, 1); // (cooled as this session begins; one read since)
    check(session((9 << 12) + 128, 64, 30) == 0 && session((9 << 12) + 128, 64, 1) == 1, "armed for nothing twice, it takes twice as much the next time: 32 such reads");
    // A read over several pages counts on each only what lies on it.
    attach();
    cool_by_streak((20 << 12) + 4000, 200, {20, 21});
    // A read over two pages counts whole against each (200 bytes and the read's own cost, 4,296): sixteen reads for either.
    // (One read since they cooled already.)
    check(session((20 << 12) + 4000, 200, 14) == 0, "a read across two pages, fifteen times: neither armed");
    check(session((20 << 12) + 4000, 200, 1) == 1 && h.armed_pages >= 2, "sixteen times: both armed, in one arming");
    // A page filled, read once and filled again, sessions apart (a pool of buffers used in turn): too far apart for the
    // streak, but an arming a store ends with no read vouched for bought nothing; two running cool the page.
    attach();
    const auto filled_and_read = [&](size_t page) { // (true: the read had the page armed)
        const unsigned before = h.armed_pages;
        session(page << 12, 4096, 1);
        const bool was_armed = h.armed_pages != before;
        if (was_armed) store(page); // (only an armed page's store is caught)
        for (int n = 0; n < 100; ++n) session(200 << 12, 4096, 1); // (other sessions, more than the streak reaches over)
        return was_armed;
    };
    check(filled_and_read(30), "a pool page's first read arms it");
    check(filled_and_read(30), "its second, a hundred sessions on, arms it again");
    // (Each store is folded in at the next session, the round's second: the second fold cools the page for 512 sessions, five
    // rounds of 101.)
    for (int n = 0; n < 5; ++n) check(!filled_and_read(30), "after two armings for nothing it cools: the next five rounds' reads leave it alone");
    check(filled_and_read(30), "its cooling over, it is armed once more");
    // For nothing again: cooled twice as long (1,024 sessions: ten rounds).
    int left_alone = 0;
    while (left_alone < 40 && !filled_and_read(30)) ++left_alone;
    check(left_alone == 10, "armed for nothing again, it cools twice as long");
    // And once more for nothing (the round that ended the loop): its early arming takes eight times the bytes by now, 64 whole
    // reads since it cooled.
    check(session(30 << 12, 4096, 63) == 0 && session(30 << 12, 4096, 1) == 1, "its early arming takes eight times the bytes after three coolings for nothing");
    // A page whose armings pay (32 whole reads vouched for between its stores) is not such a page: armed every time.
    // One whose armings vouch for a read or two is: it cools like the pool's.
    attach();
    const auto read_then_stored = [&](size_t page, int vouched_reads) {
        const unsigned before = h.armed_pages;
        uint64_t at = 0;
        session(page << 12, 4096, 1);
        const bool was_armed = h.armed_pages != before;
        log.begin_session();
        log.watch(ram.data() + (page << 12), 4096), at = log.stamp(); // (hashed again, after the arming)
        bool trusted = true;
        for (int k = 0; k < vouched_reads && was_armed; ++k) trusted = trusted && log.unwritten(ram.data() + (page << 12), 4096, at);
        log.end_session();
        if (was_armed) store(page);
        for (int n = 0; n < 100; ++n) session(200 << 12, 4096, 1);
        return was_armed && trusted;
    };
    bool always = true;
    for (int n = 0; n < 8; ++n) always = always && read_then_stored(40, 32);
    check(always, "a page whose armings pay is armed every time");
    check(read_then_stored(42, 31) && read_then_stored(42, 31) && !read_then_stored(42, 31), "31 whole reads vouched for do not pay: it cools at the third");
    // A read of twelve pages counts whole for each of them: five vouched for pay for a page's arming (5 x 53,248), four do not.
    const auto wide_then_stored = [&](size_t page, int vouched_reads) {
        const unsigned before = h.armed_pages;
        uint64_t at = 0;
        session(page << 12, 12 * 4096, 1);
        const bool was_armed = h.armed_pages != before;
        log.begin_session();
        log.watch(ram.data() + (page << 12), 12 * 4096), at = log.stamp();
        for (int k = 0; k < vouched_reads && was_armed; ++k) (void)log.unwritten(ram.data() + (page << 12), 12 * 4096, at);
        log.end_session();
        if (was_armed) store(page + 3); // (one of its pages rewritten)
        for (int n = 0; n < 100; ++n) session(200 << 12, 4096, 1);
        return was_armed;
    };
    always = true;
    for (int n = 0; n < 6; ++n) always = always && wide_then_stored(60, 5);
    check(always, "a 48 KB read vouched for five times between stores to one of its pages: that page armed every time");
    check(wide_then_stored(80, 4) && wide_then_stored(80, 4) && !wide_then_stored(80, 4), "vouched for four times: the page stored to cools at the third");
    check(read_then_stored(41, 2) && read_then_stored(41, 2) && !read_then_stored(41, 2), "a page whose armings vouch for two reads cools at the third");
    // A host that arms later: no read is trusted before the host says the page's arming is in effect.
    attach_later();
    const uint8_t *const later = ram.data() + (5 << 12);
    const auto read = [&] {
        log.begin_session();
        const bool trusted = log.unwritten(later, 4096, stamp);
        log.watch(later, 4096), stamp = log.stamp();
        log.end_session();
        return trusted;
    };
    stamp = 0;
    check(!read() && h.rearms == 1 && (h.wanted[0] >> 5 & 1), "arming later: the first read's page is given to the host");
    check(!read(), "arming later: not trusted while the arming waits");
    h.arm_wanted();
    check(!read(), "arming later: what was read before the arming came into effect is not trusted");
    check(read() && read(), "arming later: read again after it, trusted");
    store(5);
    check(!read(), "arming later: a caught store, not trusted");
    // A store caught on a page armed since the last session: it stays written when that session takes the arming.
    read();
    h.arm_wanted();
    store(5);
    check(!read() && !read(), "arming later: a store caught before the log took the arming is not lost");
    if (failures) {
        std::printf("%d failures\n", failures);
        return 1;
    }
    std::printf("ram-write-log-tests: all passed\n");
    return 0;
}
