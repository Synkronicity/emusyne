#include "pc_window_reservation.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {
using namespace el1::window_reservation;
constexpr uint64_t page = 0x4000;
constexpr uint64_t floor = 0x100000;
constexpr uint64_t ceiling = 0x200000;
struct span { uint64_t first, last; };

struct fixture {
    std::vector<span> occupied;
    std::vector<uint64_t> queries;
    std::vector<span> mappings;
    bool fail_query{}, fail_map{};

    region query(uint64_t address) {
        queries.push_back(address);
        if (fail_query) return {query_state::failed};
        for (const auto &s : occupied)
            if (s.last > address) return {query_state::occupied, s.first, s.last - s.first};
        return {query_state::no_more_regions};
    }

    bool reserve(uint64_t address, uint64_t bytes) {
        if (fail_map) return false;
        const uint64_t last = address + bytes;
        for (const auto &s : occupied)
            if (address < s.last && s.first < last) return false;
        occupied.push_back({address, last});
        std::sort(occupied.begin(), occupied.end(),
                  [](const span &a, const span &b) { return a.first < b.first; });
        mappings.push_back({address, last});
        return true;
    }

    result run(uint64_t bytes, uint64_t &cursor, uint64_t &chosen) {
        return next_fit(floor, ceiling, page, bytes, cursor, chosen,
            [&](uint64_t address) { return query(address); },
            [&](uint64_t address, uint64_t length) { return reserve(address, length); });
    }
};
}

int main() {
    unsigned checks = 0;
    const auto check = [&](bool ok) {
        ++checks;
        if (!ok) std::fprintf(stderr, "window reservation check %u failed\n", checks);
        return ok;
    };
    fixture f;
    uint64_t cursor = floor, chosen = 0;
    f.occupied = {{floor, floor + page}, {floor + 3 * page, floor + 5 * page}};
    if (!check(f.run(1, cursor, chosen) == result::reserved &&
               chosen == floor + page && cursor == floor + 2 * page &&
               f.mappings.back().last - chosen == page)) return 1;
    f.queries.clear();
    if (!check(f.run(2 * page, cursor, chosen) == result::reserved &&
               f.queries.front() == floor + 2 * page &&
               chosen == floor + 5 * page && cursor == floor + 7 * page)) return 1;
    // An upper-range miss wraps and finds a lower hole, even when the cursor is
    // exactly at the VA ceiling. The old mappings remain untouched.
    cursor = ceiling;
    f.queries.clear();
    if (!check(f.run(page, cursor, chosen) == result::reserved &&
               f.queries.front() == floor && chosen == floor + 2 * page &&
               cursor == floor + 3 * page)) return 1;
    f.occupied = {{floor, ceiling - 3 * page}};
    cursor = ceiling - 2 * page;
    if (!check(f.run(3 * page, cursor, chosen) == result::reserved &&
               chosen == ceiling - 3 * page && cursor == ceiling)) return 1;
    f.occupied = {{floor, ceiling}};
    cursor = ceiling;
    if (!check(f.run(page, cursor, chosen) == result::exhausted &&
               cursor == ceiling)) return 1;
    f.occupied.clear();
    cursor = floor;
    f.fail_query = true;
    if (!check(f.run(page, cursor, chosen) == result::query_failed &&
               cursor == floor)) return 1;
    f.fail_query = false;
    f.fail_map = true;
    if (!check(f.run(page, cursor, chosen) == result::map_failed &&
               cursor == floor && f.mappings.size() == 4)) return 1;
    f.fail_map = false;
    // Another allocator can win after the gap query but before fixed mapping.
    // The atomic map rejection must fail closed without trying a second gap.
    unsigned map_attempts = 0;
    chosen = 0xabc;
    if (!check(next_fit(floor, ceiling, page, page, cursor, chosen,
            [](uint64_t) { return region{query_state::no_more_regions}; },
            [&](uint64_t address, uint64_t length) {
                ++map_attempts;
                f.occupied.push_back({address, address + length});
                return false;
            }) == result::map_failed && map_attempts == 1 &&
            cursor == floor && chosen == 0xabc)) return 1;
    cursor = floor + 1;
    if (!check(f.run(page, cursor, chosen) == result::invalid &&
               cursor == floor + 1)) return 1;
    cursor = floor;
    if (!check(f.run(UINT64_MAX, cursor, chosen) == result::invalid &&
               cursor == floor)) return 1;
    if (!check(f.run(0, cursor, chosen) == result::invalid &&
               cursor == floor)) return 1;
    std::printf("EL1 PC window reservation: %u checks passed\n", checks);
    return 0;
}
