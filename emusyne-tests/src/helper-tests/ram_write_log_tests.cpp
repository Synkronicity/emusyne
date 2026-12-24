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
// A page cooled by its streak: read, vouched for and stored to in two sessions near each other, then the session that
// folds the second store in.
void cool_by_streak(size_t at, size_t bytes, std::initializer_list<size_t> pages) {
    for (int n = 0; n < 2; ++n) {
        session(at, bytes, 1);
        log.begin_session();
        log.watch(ram.data() + at, bytes);
        const uint64_t stamp = log.stamp();
        check(log.unwritten(ram.data() + at, bytes, stamp), "(setting up: the read after the arming is vouched for)");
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
    check(session(7 << 12, 4096, 7) == 0 && h.rearms == armed, "seven whole reads of a cooling page: left alone");
    check(session(7 << 12, 4096, 8) == 1, "the eighth whole read in a session arms it there and then");

    // Small reads of a cooling page: by their bytes, eight times the page in all.
    attach();
    cool_by_streak(9 << 12, 64, {9});
    check(session((9 << 12) + 128, 64, 200) == 0, "200 reads of 64 bytes of a cooling page: left alone (12.8 KB)");
    check(session((9 << 12) + 128, 64, 511) == 0, "511 of them (32,704 bytes): left alone");
    check(session((9 << 12) + 128, 64, 512) == 1, "512 of them (32,768 bytes): armed");
    // A read over several pages counts on each only what lies on it.
    attach();
    cool_by_streak((20 << 12) + 4000, 200, {20, 21});
    // 96 bytes on page 20, 104 on page 21: page 21 reaches 32,768 at its 316th read, page 20 at its 342nd.
    check(session((20 << 12) + 4000, 200, 315) == 0, "a read across two pages, 315 times: neither armed");
    check(session((20 << 12) + 4000, 200, 316) == 1, "316 times: the page with more of it armed");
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
    // reads in a session.
    check(session(30 << 12, 4096, 63) == 0 && session(30 << 12, 4096, 64) == 1, "its early arming takes eight times the bytes after three coolings for nothing");
    // A page read and vouched for between its stores is not such a page: armed every time.
    attach();
    const auto read_twice_then_stored = [&](size_t page) {
        const unsigned before = h.armed_pages;
        uint64_t at = 0;
        session(page << 12, 4096, 1);
        log.begin_session();
        log.watch(ram.data() + (page << 12), 4096), at = log.stamp(); // (hashed again, after the arming)
        const bool trusted = log.unwritten(ram.data() + (page << 12), 4096, at);
        log.end_session();
        const bool was_armed = h.armed_pages != before;
        if (was_armed) store(page);
        for (int n = 0; n < 100; ++n) session(200 << 12, 4096, 1);
        return was_armed && trusted;
    };
    bool always = true;
    for (int n = 0; n < 8; ++n) always = always && read_twice_then_stored(40);
    check(always, "a page vouched for between its stores is armed every time");
    if (failures) {
        std::printf("%d failures\n", failures);
        return 1;
    }
    std::printf("ram-write-log-tests: all passed\n");
    return 0;
}
