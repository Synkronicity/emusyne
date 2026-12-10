#pragma once
#include "helpers/int.h"
#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

namespace coherence {
struct page_set {
    std::vector<u64> bits;
    u64 begin{~0ull}, end{};
    std::vector<std::pair<u64, u64>> spans;
    void clear() {
        if (begin < end) std::fill(bits.begin() + (begin >> 18), bits.begin() + ((end - 1) >> 18) + 1, 0);
        begin = ~0ull;
        end = 0;
        spans.clear();
    }

    bool add(u64 from, u64 to, u64 memory_size) {
        to = std::min(to, memory_size);
        if (from >= to) return false;
        const std::pair<u64, u64> span{from, to};
        if (std::find(spans.end() - static_cast<std::ptrdiff_t>(std::min<size_t>(spans.size(), 8)), spans.end(), span) ==
            spans.end())
            spans.push_back(span);
        if (bits.size() << 18 < memory_size) bits.resize(static_cast<size_t>((memory_size + (static_cast<u64>(1) << 18) - 1) >> 18), 0);
        const u64 first = from >> 12, last = (to - 1) >> 12;
        bool grew = false;
        for (u64 word = first >> 6; word <= last >> 6; ++word) {
            u64 mask = ~static_cast<u64>(0);
            if (word == first >> 6) mask &= ~static_cast<u64>(0) << (first & 63);
            if (word == last >> 6) mask &= ~static_cast<u64>(0) >> (63 - (last & 63));
            grew |= (bits[word] & mask) != mask;
            bits[word] |= mask;
        }
        begin = std::min(begin, first << 12);
        end = std::max(end, (last + 1) << 12);
        return grew;
    }

    // The pages from..to leave the set; begin and end stay as its bounds, and spans as its ranges, which overlaps
    // and touches reach only through the pages.
    void remove(u64 from, u64 to) {
        if (from >= end || to <= begin || from >= to) return;
        const u64 last = (std::min(to, end) - 1) >> 12;
        for (u64 page = std::max(from, begin) >> 12; page <= last; ++page)
            bits[page >> 6] &= ~(static_cast<u64>(1) << (page & 63));
    }

    [[nodiscard]] bool overlaps(u64 from, u64 to) const {
        if (from >= end || to <= begin || from >= to) return false;
        const u64 last = (std::min(to, end) - 1) >> 12;
        for (u64 page = std::max(from, begin) >> 12; page <= last; ++page)
            if ((bits[page >> 6] >> (page & 63)) & 1) return true;
        return false;
    }

    [[nodiscard]] bool touches(u64 from, u64 to) const {
        if (!overlaps(from, to)) return false;
        for (const auto &[first, last] : spans)
            if (first < to && from < last) return true;
        return false;
    }
};
}
