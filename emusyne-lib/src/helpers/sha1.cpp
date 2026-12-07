#include <algorithm>

#include "sha1.h"

#if defined(__aarch64__) && defined(__ARM_FEATURE_SHA2)
#include <arm_neon.h>
#define SHA1_ARM 1
#endif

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

#if SHA1_ARM
// ARMv8's SHA-1 instructions: four rounds an instruction (sha1c, sha1p, sha1m by the round's
// function), the next rounds' e from sha1h, the message schedule four words at a time (sha1su0,
// then sha1su1 with the four words before).
void compress_arm(u32 (&h)[5], const u8 *blocks, size_t count) {
    static constexpr u32 K[4] = {0x5a827999, 0x6ed9eba1, 0x8f1bbcdc, 0xca62c1d6};
    uint32x4_t abcd = vld1q_u32(h);
    u32 e = h[4];
    for (; count; --count, blocks += 64) {
        const uint32x4_t abcd_in = abcd;
        const u32 e_in = e;
        uint32x4_t w[4];
        for (u32 i = 0; i < 4; ++i) w[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(blocks + 16 * i)));
        for (u32 g = 0; g < 20; ++g) {
            if (g >= 4) w[g & 3] = vsha1su1q_u32(vsha1su0q_u32(w[g & 3], w[(g + 1) & 3], w[(g + 2) & 3]), w[(g + 3) & 3]);
            const uint32x4_t wk = vaddq_u32(w[g & 3], vdupq_n_u32(K[g / 5]));
            const u32 e_next = vsha1h_u32(vgetq_lane_u32(abcd, 0));
            abcd = g < 5 ? vsha1cq_u32(abcd, e, wk) : (g >= 10 && g < 15) ? vsha1mq_u32(abcd, e, wk) : vsha1pq_u32(abcd, e, wk);
            e = e_next;
        }
        abcd = vaddq_u32(abcd, abcd_in);
        e += e_in;
    }
    vst1q_u32(h, abcd);
    h[4] = e;
}
#endif

} // namespace

void compress_blocks_portable(u32 (&h)[5], const u8 *blocks, size_t count) {
    for (; count; --count, blocks += 64) compress(h, blocks);
}

void compress_blocks(u32 (&h)[5], const u8 *blocks, size_t count) {
#if SHA1_ARM
    compress_arm(h, blocks, count);
#else
    compress_blocks_portable(h, blocks, count);
#endif
}

bool compress_is_native() {
#if SHA1_ARM
    return true;
#else
    return false;
#endif
}

void context::update(std::span<const u8> bytes) {
    total += bytes.size();
    size_t at = 0;
    if (filled) {
        const size_t take = std::min<size_t>(64 - filled, bytes.size());
        std::copy_n(bytes.data(), take, block + filled);
        filled += static_cast<u32>(take);
        at = take;
        if (filled < 64) return;
        compress_blocks(h, block, 1);
        filled = 0;
    }
    const size_t whole = (bytes.size() - at) / 64;
    compress_blocks(h, bytes.data() + at, whole);
    at += whole * 64;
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
