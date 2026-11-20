//
// Created by RadDad772 on 3/10/24.
//

#pragma once

#include "helpers/int.h"

inline u64 cR8(const void *ptr, const u32 addr) {
    return static_cast<const u8 *>(ptr)[addr];
}

inline u64 cR16(const void *ptr, const u32 addr) {
    return *reinterpret_cast<const u16 *>(static_cast<const u8 *>(ptr) + addr);
}

inline u64 cR16_be(const void *ptr, const u32 addr) {
    u16 a = *reinterpret_cast<const u16 *>(static_cast<const u8 *>(ptr) + addr);
    return bswap_16(a);
}

inline u64 cR32(const void *ptr, const u32 addr) {
    return *reinterpret_cast<const u32 *>(static_cast<const u8 *>(ptr) + addr);
}

inline u64 cR32_be(const void *ptr, const u32 addr) {
    u32 a = *reinterpret_cast<const u32 *>(static_cast<const u8 *>(ptr) + addr);
    return bswap_32(a);
}

inline u64 cR64(const void *ptr, const u32 addr) {
    return *reinterpret_cast<const u64 *>(static_cast<const u8 *>(ptr) + addr);
}

inline u64 cR64_be(const void *ptr, const u32 addr) {
    u64 a = *reinterpret_cast<const u64 *>(static_cast<const u8 *>(ptr) + addr);
    return bswap_64(a);
}

inline void cW8(void *ptr, u32 addr, u64 val) {
    static_cast<u8 *>(ptr)[addr] = val;
}

inline void cW16(void *ptr, u32 addr, u64 val) {
    *reinterpret_cast<u16 *>(static_cast<u8 *>(ptr) + addr) = val;
}

inline void cW32(void *ptr, u32 addr, u64 val) {
    *reinterpret_cast<u32 *>(static_cast<u8 *>(ptr) + addr) = val;
}

inline void cW64(void *ptr, u32 addr, u64 val) {
    *reinterpret_cast<u64 *>(static_cast<u8 *>(ptr) + addr) = val;
}

inline u64 (*cR[9])(const void *, const u32) = {
        nullptr,
        &cR8,
        &cR16,
        nullptr,
        &cR32,
        nullptr,
        nullptr,
        nullptr,
        &cR64
};

inline u64 (*cR_be[9])(const void *, const u32) = {
        nullptr,
        &cR8,
        &cR16_be,
        nullptr,
        &cR32_be,
        nullptr,
        nullptr,
        nullptr,
        &cR64_be
};


inline void (*cW[9])(void *, u32, u64) = {
        nullptr,
        &cW8,
        &cW16,
        nullptr,
        &cW32,
        nullptr,
        nullptr,
        nullptr,
        &cW64
};

template<u8 sz> u64 cRT(const void *ptr, u32 addr) {
    if constexpr (sz == 1) return static_cast<const u8 *>(ptr)[addr];
    if constexpr (sz == 2) return *reinterpret_cast<const u16 *>(static_cast<const u8 *>(ptr) + addr);
    if constexpr (sz == 4) return *reinterpret_cast<const u32 *>(static_cast<const u8 *>(ptr) + addr);
    if constexpr (sz == 8) return *reinterpret_cast<const u64 *>(static_cast<const u8 *>(ptr) + addr);
}

template<u8 sz> u64 cRT_be(const void *ptr, u32 addr) {
    if constexpr (sz == 1) return static_cast<const u8 *>(ptr)[addr];
    if constexpr (sz == 2) return bswap_16(*reinterpret_cast<const u16 *>(static_cast<const u8 *>(ptr) + addr));
    if constexpr (sz == 4) return bswap_32(*reinterpret_cast<const u32 *>(static_cast<const u8 *>(ptr) + addr));
    if constexpr (sz == 8) return bswap_64(*reinterpret_cast<const u64 *>(static_cast<const u8 *>(ptr) + addr));
}

template<u8 sz> void cWT(void *ptr, u32 addr, u64 val) {
    if constexpr (sz == 1) static_cast<u8 *>(ptr)[addr] = static_cast<u8>(val);
    if constexpr (sz == 2) *reinterpret_cast<u16 *>(static_cast<u8 *>(ptr) + addr) = static_cast<u16>(val);
    if constexpr (sz == 4) *reinterpret_cast<u32 *>(static_cast<u8 *>(ptr) + addr) = static_cast<u32>(val);
    if constexpr (sz == 8) *reinterpret_cast<u64 *>(static_cast<u8 *>(ptr) + addr) = static_cast<u64>(val);
}

template<u8 sz> void cWT_be(void *ptr, u32 addr, u64 val) {
    if constexpr (sz == 1) static_cast<u8 *>(ptr)[addr] = static_cast<u8>(val);
    if constexpr (sz == 2) *reinterpret_cast<u16 *>(static_cast<u8 *>(ptr) + addr) = bswap_16(static_cast<u16>(val));
    if constexpr (sz == 4) *reinterpret_cast<u32 *>(static_cast<u8 *>(ptr) + addr) = bswap_32(static_cast<u32>(val));
    if constexpr (sz == 8) *reinterpret_cast<u64 *>(static_cast<u8 *>(ptr) + addr) = bswap_64(static_cast<u64>(val));
}
