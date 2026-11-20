#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#if defined(__ARM_FEATURE_CRC32) && __ARM_FEATURE_CRC32
#include <arm_acle.h>
#endif
namespace X86::code_hashing {
#if defined(__aarch64__) && !defined(__ARM_FEATURE_CRC32)
#define X86_CODE_HASH_PAIRED_CRC 0
inline constexpr uint64_t seed = UINT64_C(14695981039346656037);
#else
#define X86_CODE_HASH_PAIRED_CRC 1
inline constexpr uint64_t seed = UINT64_MAX;
#endif
inline constexpr uint64_t format = X86_CODE_HASH_PAIRED_CRC ? 2 : 1;
template<uint32_t Polynomial> constexpr auto make_tables() {
    std::array<std::array<uint32_t, 256>, 8> t{};
    for (u32 n = 0; n < 256; ++n) {
        uint32_t v = n;
        for (u32 bit = 0; bit < 8; ++bit) v = (v >> 1) ^ ((0u - (v & 1)) & Polynomial);
        t[0][n] = v;
    }
    for (u32 part = 1; part < 8; ++part) for (u32 n = 0; n < 256; ++n) {
        const auto v = t[part - 1][n];
        t[part][n] = (v >> 8) ^ t[0][v & 255];
    }
    return t;
}

inline constexpr auto ieee = make_tables<0xedb88320u>();
inline constexpr auto castagnoli = make_tables<0x82f63b78u>();
inline uint32_t wide(uint32_t state, uint64_t word, const auto &table) {
    word ^= state;
    return table[7][word & 255] ^ table[6][(word >> 8) & 255] ^
           table[5][(word >> 16) & 255] ^ table[4][(word >> 24) & 255] ^
           table[3][(word >> 32) & 255] ^ table[2][(word >> 40) & 255] ^
           table[1][(word >> 48) & 255] ^ table[0][word >> 56];
}

template<bool Accelerated = true>
inline uint64_t append(uint64_t state, const void *data, size_t size) {
    const auto *p = static_cast<const uint8_t *>(data);
#if !X86_CODE_HASH_PAIRED_CRC
    while (size--) state = (state ^ *p++) * UINT64_C(1099511628211);
    return state;
#else
    uint32_t a = state, b = state >> 32;
    while (size >= 8) {
        uint64_t v; std::memcpy(&v, p, 8);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        v = __builtin_bswap64(v);
#endif
#if defined(__ARM_FEATURE_CRC32) && __ARM_FEATURE_CRC32
        if constexpr (Accelerated) { a = __crc32d(a, v); b = __crc32cd(b, v); }
        else
#endif
        { a = wide(a, v, ieee); b = wide(b, v, castagnoli); }
        p += 8; size -= 8;
    }
    while (size--) {
        const uint8_t v = *p++;
#if defined(__ARM_FEATURE_CRC32) && __ARM_FEATURE_CRC32
        if constexpr (Accelerated) { a = __crc32b(a, v); b = __crc32cb(b, v); }
        else
#endif
        { a = (a >> 8) ^ ieee[0][(a ^ v) & 255]; b = (b >> 8) ^ castagnoli[0][(b ^ v) & 255]; }
    }
    return static_cast<uint64_t>(a) | (static_cast<uint64_t>(b) << 32);
#endif
}

inline uint64_t append_byte(uint64_t state, uint8_t value) {
    return append(state, &value, 1);
}
}
