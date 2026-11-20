#pragma once

#include <cstdint>
#include <limits>

namespace el1::window_reservation {

enum class query_state { occupied, no_more_regions, failed };
struct region {
    query_state state;
    uint64_t address{};
    uint64_t bytes{};
};
enum class result { reserved, exhausted, query_failed, map_failed, invalid };

template<typename Query, typename Reserve>
result next_fit(uint64_t floor, uint64_t ceiling, uint64_t page, uint64_t bytes,
                uint64_t &cursor, uint64_t &chosen, Query &&query, Reserve &&reserve) {
    if (!page || (page & (page - 1)) || !bytes ||
        bytes > std::numeric_limits<uint64_t>::max() - (page - 1) ||
        floor >= ceiling || (floor & (page - 1)) || (ceiling & (page - 1)) ||
        cursor < floor || cursor > ceiling || (cursor & (page - 1))) return result::invalid;
    const uint64_t length = (bytes + page - 1) & ~(page - 1);
    if (length > ceiling - floor) return result::exhausted;

    const auto scan = [&](uint64_t begin, uint64_t limit) -> result {
        uint64_t address = begin;
        while (address < limit && length <= limit - address) {
            const region occupied = query(address);
            if (occupied.state == query_state::failed) return result::query_failed;
            if (occupied.state == query_state::no_more_regions ||
                (occupied.address >= address && length <= occupied.address - address)) {
                if (!reserve(address, length)) return result::map_failed;
                chosen = address;
                cursor = address + length;
                return result::reserved;
            }
            if (occupied.address > std::numeric_limits<uint64_t>::max() - occupied.bytes ||
                occupied.address + occupied.bytes <= address ||
                occupied.address + occupied.bytes >
                    std::numeric_limits<uint64_t>::max() - (page - 1)) return result::query_failed;
            address = (occupied.address + occupied.bytes + page - 1) & ~(page - 1);
        }
        return result::exhausted;
    };

    const result upper = scan(cursor, ceiling);
    return upper == result::exhausted && cursor > floor ? scan(floor, ceiling) : upper;
}

} // namespace el1::window_reservation
