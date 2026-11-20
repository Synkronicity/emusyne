#pragma once
#include <cstring>
#include <span>

#include "helpers/int.h"

// An Xbox's EEPROM (256 bytes) then its MCPX CMOS (256).
namespace machine_nvram {
constexpr u64 header_bytes = 16;
constexpr u64 capacity = 512;
constexpr u64 file_bytes = header_bytes + capacity;

[[nodiscard]] inline u64 stored(const u8 *record) {
    if (std::memcmp(record, "EMNVRM1", 8)) return 0;
    u64 count = 0;
    for (u32 n = 0; n < 8; ++n) count |= static_cast<u64>(record[8 + n]) << (n * 8);
    return count <= capacity ? count : 0;
}

[[nodiscard]] inline u8 *bytes(u8 *record) { return record + header_bytes; }

inline void store(u8 *record, std::span<const u8> in) {
    if (in.size() > capacity) return;
    std::memcpy(record + header_bytes, in.data(), in.size());
    for (u32 n = 0; n < 8; ++n) record[8 + n] = static_cast<u8>(static_cast<u64>(in.size()) >> (n * 8));
    std::memcpy(record, "EMNVRM1", 8);
}
} // namespace machine_nvram
