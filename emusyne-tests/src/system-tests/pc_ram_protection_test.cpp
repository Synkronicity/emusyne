#include "component/cpu/x86/host_mmu/protection.h"
#include <array>
#include <cstdio>
#include <random>
#include <tuple>
#include <vector>

namespace {

using X86::host_mmu::detail::ram_protection;
constexpr uint32_t pages = 48;
constexpr uint32_t contexts = 3;
constexpr int read_only = 1, read_write = 3;

// The three clients' own state, as host_mmu keeps it, and every protect call made on RAM.
struct machine {
    std::array<std::array<uint8_t, pages>, contexts> table_page{};
    std::array<uint16_t, pages> table_refs{};
    std::array<uint8_t, pages> fetch_a{};
    std::array<uint8_t, pages> write_log{};
    std::vector<std::tuple<uint32_t, uint32_t, int>> calls;
    uint32_t call_index = 0;
    ram_protection protection;
    bool with_reasons = false;

    machine(bool reasons) : with_reasons(reasons) { protection.reasons.assign(pages, 0); }

    // Some calls fail, the same ones in both machines, to reach the paths that handle a failure.
    int protect(uint32_t first, uint32_t count, int prot) {
        calls.emplace_back(first, count, prot);
        return ++call_index % 29 == 7 ? -1 : 0;
    }

    bool others_hold(uint32_t page, uint8_t mine) const {
        if (with_reasons) return protection.held(page, static_cast<uint8_t>(0x7 & ~mine));
        return (mine != ram_protection::table && table_refs[page]) ||
               (mine != ram_protection::fetch_a && fetch_a[page]) ||
               (mine != ram_protection::write_log && write_log[page]);
    }

    void track(uint32_t context, uint32_t page) {
        if (table_page[context][page]) return;
        if (!table_refs[page] && protect(page, 1, read_only) != 0) return;
        table_page[context][page] = 1;
        table_refs[page]++;
        if (with_reasons) protection.hold(page, ram_protection::table);
    }

    void untrack(uint32_t context, uint32_t page) {
        if (!table_page[context][page]) return;
        table_page[context][page] = 0;
        if (table_refs[page]) --table_refs[page];
        if (table_refs[page]) return;
        const bool last = with_reasons ? protection.release(page, ram_protection::table)
                                       : !fetch_a[page] && !write_log[page];
        if (last) protect(page, 1, read_write);
    }

    void untrack_all(uint32_t context) {
        for (uint32_t page = 0; page < pages; ++page) {
            if (!table_page[context][page]) continue;
            table_page[context][page] = 0;
            if (!table_refs[page] || --table_refs[page] != 0) continue;
            const bool last = with_reasons ? protection.release(page, ram_protection::table)
                                           : !fetch_a[page] && !write_log[page];
            if (last) protect(page, 1, read_write);
        }
    }

    void watch(uint32_t page) {
        if (fetch_a[page]) return;
        const bool already = with_reasons ? protection.held(page, ram_protection::table) : table_refs[page] != 0;
        if (!already && protect(page, 1, read_only) != 0) return;
        fetch_a[page] = 1;
        if (with_reasons) protection.hold(page, ram_protection::fetch_a);
    }

    void store(uint32_t page, bool open_primary) {
        write_log[page] = 0;
        const bool last = with_reasons ? protection.release(page, ram_protection::write_log)
                                       : !table_refs[page] && !fetch_a[page];
        if (open_primary && last) protect(page, 1, read_write);
    }

    void write_fault(uint32_t page) {
        if (write_log[page]) store(page, true);
        for (uint32_t context = 0; context < contexts; ++context) untrack(context, page);
        if (fetch_a[page]) {
            fetch_a[page] = 0;
            const bool last = with_reasons ? protection.release(page, ram_protection::fetch_a)
                                           : !table_refs[page] && !write_log[page];
            if (last) protect(page, 1, read_write);
        }
    }

    void internal_write(uint32_t page, bool before) {
        const bool tables = with_reasons ? protection.held(page, ram_protection::table) : table_refs[page] != 0;
        const bool fetch = with_reasons ? protection.held(page, ram_protection::fetch_a) : fetch_a[page] != 0;
        if (!(tables || fetch)) return;
        if (before && write_log[page]) store(page, false);
        if (protect(page, 1, before ? read_write : read_only) == 0) return;
        if (tables)
            for (uint32_t context = 0; context < contexts; ++context) untrack(context, page);
        if (fetch) {
            fetch_a[page] = 0;
            if (with_reasons) protection.drop(page, ram_protection::fetch_a);
        }
    }

    void reprotect(uint64_t bits) {
        uint32_t run = 0, run_pages = 0;
        const auto protect_run = [&] {
            if (!run_pages) return true;
            if (protect(run, run_pages, read_only) != 0) return false;
            for (uint32_t page = run; page < run + run_pages; ++page) {
                write_log[page] = 1;
                if (with_reasons) protection.hold(page, ram_protection::write_log);
            }
            run_pages = 0;
            return true;
        };
        for (uint32_t page = 0; page < pages; ++page) {
            if (!(bits >> page & 1) || write_log[page]) continue;
            if (run_pages && run + run_pages != page && !protect_run()) return;
            if (!run_pages) run = page;
            run_pages++;
        }
        protect_run();
    }

    void foreign_store(uint32_t page) {
        const bool held = with_reasons ? protection.held(page, ram_protection::table | ram_protection::fetch_a)
                                       : table_refs[page] || fetch_a[page];
        if (held) return;
        protect(page, 1, read_write);
    }

    void take_foreign(uint32_t page) {
        write_log[page] = 0;
        if (with_reasons) protection.drop(page, ram_protection::write_log);
    }

    bool mirrors() const {
        for (uint32_t page = 0; page < pages; ++page) {
            const uint8_t expected = (table_refs[page] ? ram_protection::table : 0) |
                                     (fetch_a[page] ? ram_protection::fetch_a : 0) |
                                     (write_log[page] ? ram_protection::write_log : 0);
            if (protection.reasons[page] != expected) return false;
        }
        return true;
    }
};

}

int main() {
    std::mt19937_64 random(0xC0DE2025);
    unsigned checks = 0;
    for (unsigned trial = 0; trial < 4000; ++trial) {
        machine before(false), after(true);
        for (unsigned step = 0; step < 400; ++step) {
            const uint32_t op = random() % 10, page = random() % pages, context = random() % contexts;
            const uint64_t bits = random() & random();
            const bool flag = random() & 1, open = random() & 1;
            for (machine *m : {&before, &after}) {
                switch (op) {
                case 0: case 1: m->track(context, page); break;
                case 2: m->untrack(context, page); break;
                case 3: if (step % 7 == 0) m->untrack_all(context); break;
                case 4: m->watch(page); break;
                case 5: m->write_fault(page); break;
                case 6: m->internal_write(page, flag); break;
                case 7: m->reprotect(bits); break;
                case 8: if (flag) m->store(page, open); else m->foreign_store(page); break;
                case 9: if (flag) m->take_foreign(page); break;
                }
            }
            if (before.calls != after.calls || !after.mirrors()) {
                std::fprintf(stderr, "RAM protection differs: trial %u step %u op %u page %u\n", trial, step, op, page);
                return 1;
            }
            ++checks;
        }
    }
    std::printf("RAM protection reasons: %u checks, the same protect calls as the three clients' own state\n", checks);
    return 0;
}
