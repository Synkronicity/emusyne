#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace el1::x86_resident {
namespace {
constexpr size_t alias_bytes = 32768;
constexpr size_t alias_capacity = 2048;
struct file_span { int fd; uint64_t offset; uint8_t *host; size_t bytes; };
struct alias_span { uint64_t address; uint16_t slot; uint8_t live; };

template<class Adapter>
inline void release_aliases(Adapter &s, uint64_t address, size_t bytes) {
    const uint64_t end = address + bytes;
    auto first = std::lower_bound(s.aliases.begin(), s.aliases.begin() + s.aliases_used,
        address, [](const alias_span &a, uint64_t va) { return a.address + alias_bytes <= va; });
    size_t read = static_cast<size_t>(first - s.aliases.begin()), write = read;
    while (read < s.aliases_used && s.aliases[read].address < end) {
        auto entry = s.aliases[read++];
        for (unsigned p = 0; p < 8; p++) {
            const uint64_t page = entry.address + p * 4096;
            if (page >= address && page < end) entry.live &= ~(1u << p);
        }
        if (entry.live) s.aliases[write++] = entry;
        else s.free_slots[s.free_count++] = entry.slot;
    }
    const size_t removed = read - write;
    if (removed) {
        std::memmove(s.aliases.data() + write, s.aliases.data() + read,
                     (s.aliases_used - read) * sizeof(alias_span));
        s.aliases_used -= removed;
    }
}
} // namespace
} // namespace el1::x86_resident
