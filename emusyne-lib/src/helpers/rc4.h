#pragma once
#include <array>
#include <span>
#include <utility>

#include "helpers/int.h"

// RC4 over `data` in place: the same call encrypts and decrypts.
inline void rc4(std::span<const u8> key, std::span<u8> data) {
    std::array<u8, 256> s{};
    for (u32 i = 0; i < 256; ++i) s[i] = static_cast<u8>(i);
    for (u32 i = 0, j = 0; i < 256; ++i) {
        j = (j + s[i] + key[i % key.size()]) & 0xff;
        std::swap(s[i], s[j]);
    }
    for (u32 n = 0, i = 0, j = 0; n < data.size(); ++n) {
        i = (i + 1) & 0xff;
        j = (j + s[i]) & 0xff;
        std::swap(s[i], s[j]);
        data[n] ^= s[(s[i] + s[j]) & 0xff];
    }
}
