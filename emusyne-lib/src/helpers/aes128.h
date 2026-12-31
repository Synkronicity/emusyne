#pragma once
#include <array>
#include <cstring>
#include <span>

#include "helpers/int.h"

// AES-128 (FIPS 197), the inverse cipher alone: a block, and blocks chained (CBC).
namespace aes128 {
namespace detail {
constexpr u8 twice(u8 x) { return static_cast<u8>((x << 1) ^ ((x >> 7) * 0x1b)); }
constexpr u8 times(u8 a, u8 b) {
    u8 r = 0;
    for (; b; b >>= 1, a = twice(a))
        if (b & 1) r ^= a;
    return r;
}
struct tables {
    std::array<u8, 256> box{}, back{}, by9{}, by11{}, by13{}, by14{};
};
constexpr tables made() {
    tables t;
    // The S-box: each byte's inverse in GF(2^8), then the affine map (p runs through the powers of 3, q through their inverses).
    u8 p = 1, q = 1;
    do {
        p = static_cast<u8>(p ^ twice(p));
        q = static_cast<u8>(q ^ (q << 1));
        q = static_cast<u8>(q ^ (q << 2));
        q = static_cast<u8>(q ^ (q << 4));
        if (q & 0x80) q ^= 0x09;
        const auto turned = [q](int n) { return static_cast<u8>((q << n) | (q >> (8 - n))); };
        t.box[p] = static_cast<u8>(q ^ turned(1) ^ turned(2) ^ turned(3) ^ turned(4) ^ 0x63);
    } while (p != 1);
    t.box[0] = 0x63;
    for (u32 i = 0; i < 256; ++i) {
        t.back[t.box[i]] = static_cast<u8>(i);
        t.by9[i] = times(static_cast<u8>(i), 9), t.by11[i] = times(static_cast<u8>(i), 11);
        t.by13[i] = times(static_cast<u8>(i), 13), t.by14[i] = times(static_cast<u8>(i), 14);
    }
    return t;
}
inline constexpr tables T = made();
} // namespace detail

struct decryptor {
    explicit decryptor(const u8 *key) {
        std::memcpy(keys.data(), key, 16);
        u8 round = 1;
        for (u32 i = 16; i < keys.size(); i += 4) {
            u8 t[4] = {keys[i - 4], keys[i - 3], keys[i - 2], keys[i - 1]};
            if (i % 16 == 0) {
                const u8 first = t[0];
                t[0] = detail::T.box[t[1]] ^ round, t[1] = detail::T.box[t[2]], t[2] = detail::T.box[t[3]], t[3] = detail::T.box[first];
                round = detail::twice(round);
            }
            for (u32 j = 0; j < 4; ++j) keys[i + j] = keys[i - 16 + j] ^ t[j];
        }
    }

    // One block; `in` and `out` may be the same.
    void block(const u8 *in, u8 *out) const {
        const auto &T = detail::T;
        u8 s[16], t[16];
        for (u32 i = 0; i < 16; ++i) s[i] = in[i] ^ keys[160 + i];
        for (u32 round = 9;; --round) {
            // The rows turned back and each byte through the inverse box, then the round's key.
            static constexpr u8 FROM[16] = {0, 13, 10, 7, 4, 1, 14, 11, 8, 5, 2, 15, 12, 9, 6, 3};
            const u8 *k = &keys[16 * round];
            for (u32 i = 0; i < 16; ++i) t[i] = T.back[s[FROM[i]]] ^ k[i];
            if (!round) break;
            for (u32 c = 0; c < 16; c += 4) {
                const u8 a = t[c], b = t[c + 1], d = t[c + 2], e = t[c + 3];
                s[c] = T.by14[a] ^ T.by11[b] ^ T.by13[d] ^ T.by9[e];
                s[c + 1] = T.by9[a] ^ T.by14[b] ^ T.by11[d] ^ T.by13[e];
                s[c + 2] = T.by13[a] ^ T.by9[b] ^ T.by14[d] ^ T.by11[e];
                s[c + 3] = T.by11[a] ^ T.by13[b] ^ T.by9[d] ^ T.by14[e];
            }
        }
        std::memcpy(out, t, 16);
    }

    // Whole blocks of `data` in place, chained: `before` is the 16 cipher bytes ahead of them (the IV for the first).
    void chained(std::span<u8> data, const u8 *before) const {
        u8 last[16], held[16];
        std::memcpy(last, before, 16);
        for (size_t at = 0; at + 16 <= data.size(); at += 16) {
            std::memcpy(held, &data[at], 16);
            block(held, &data[at]);
            for (u32 i = 0; i < 16; ++i) data[at + i] ^= last[i];
            std::memcpy(last, held, 16);
        }
    }

    std::array<u8, 176> keys;
};
} // namespace aes128
