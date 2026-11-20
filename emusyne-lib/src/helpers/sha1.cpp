#include <algorithm>

#include "sha1.h"

namespace sha1 {

namespace {

u32 rol(u32 v, u32 n) { return (v << n) | (v >> (32 - n)); }

void compress(u32 (&h)[5], const u8 *block) {
    u32 w[80];
    for (u32 n = 0; n < 16; ++n)
        w[n] = (u32{block[4 * n]} << 24) | (u32{block[4 * n + 1]} << 16) | (u32{block[4 * n + 2]} << 8) | block[4 * n + 3];
    for (u32 n = 16; n < 80; ++n) w[n] = rol(w[n - 3] ^ w[n - 8] ^ w[n - 14] ^ w[n - 16], 1);
    u32 a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (u32 n = 0; n < 80; ++n) {
        const u32 f = n < 20 ? (b & c) | (~b & d) : n < 40 ? b ^ c ^ d : n < 60                                       ? (b & c) | (b & d) | (c & d) : b ^ c ^ d;
        const u32 k = n < 20 ? 0x5a827999 : n < 40 ? 0x6ed9eba1 : n < 60                               ? 0x8f1bbcdc : 0xca62c1d6;
        const u32 t = rol(a, 5) + f + e + k + w[n];
        e = d;
        d = c;
        c = rol(b, 30);
        b = a;
        a = t;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
}

} // namespace

void context::update(std::span<const u8> bytes) {
    total += bytes.size();
    size_t at = 0;
    if (filled) {
        const size_t take = std::min<size_t>(64 - filled, bytes.size());
        std::copy_n(bytes.data(), take, block + filled);
        filled += static_cast<u32>(take);
        at = take;
        if (filled < 64) return;
        compress(h, block);
        filled = 0;
    }
    for (; at + 64 <= bytes.size(); at += 64) compress(h, bytes.data() + at);
    std::copy(bytes.begin() + static_cast<std::ptrdiff_t>(at), bytes.end(), block);
    filled = static_cast<u32>(bytes.size() - at);
}

digest context::finish() const {
    context last = *this;
    const u64 bits = total * 8;
    u8 tail[72]{0x80};
    const size_t pad = (filled < 56 ? 56 : 120) - filled;
    for (u32 n = 0; n < 8; ++n) tail[pad + n] = static_cast<u8>(bits >> (56 - 8 * n));
    last.update({tail, pad + 8});
    digest out{};
    for (u32 n = 0; n < 20; ++n) out[n] = static_cast<u8>(last.h[n / 4] >> (24 - 8 * (n % 4)));
    return out;
}

digest hash(std::span<const u8> bytes) {
    context c;
    c.update(bytes);
    return c.finish();
}

hmac_key::hmac_key(std::span<const u8> key) {
    u8 pad[64]{};
    if (key.size() > 64) {
        const digest short_key = hash(key);
        std::copy(short_key.begin(), short_key.end(), pad);
    } else
        std::copy(key.begin(), key.end(), pad);
    u8 in[64], out[64];
    for (u32 n = 0; n < 64; ++n) {
        in[n] = pad[n] ^ 0x36;
        out[n] = pad[n] ^ 0x5c;
    }
    inner.update(in);
    outer.update(out);
}

hmac_key::hmac_key(const std::array<u32, 5> &inner_state, const std::array<u32, 5> &outer_state) {
    std::copy(inner_state.begin(), inner_state.end(), inner.h);
    std::copy(outer_state.begin(), outer_state.end(), outer.h);
    inner.total = outer.total = 64;
}

digest hmac_key::finish(const context &started) const {
    const digest inner_digest = started.finish();
    context c = outer;
    c.update(inner_digest);
    return c.finish();
}

digest hmac_key::sign(std::span<const u8> bytes) const {
    context c = inner;
    c.update(bytes);
    return finish(c);
}

digest hmac(std::span<const u8> key, std::span<const u8> bytes) { return hmac_key(key).sign(bytes); }

} // namespace sha1
