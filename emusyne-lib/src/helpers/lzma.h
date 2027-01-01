#pragma once
#include <algorithm>
#include <array>
#include <span>
#include <vector>

#include "helpers/int.h"

// LZMA, unpacked: a stream of 7-Zip's range coder behind its properties (the byte of lc, lp and pb, and the dictionary's size),
// with its end mark or without one.
struct lzma {
    // `in`, the stream from its first byte (a 0), into `out`, `most` bytes at most: up to its end mark, the end of `in`, or the
    // first thing no packer writes (a distance past what is unpacked or past the dictionary), which is how a stream with no
    // end mark ends where its unpacked size is not known: at what follows it. Returns the bytes of `in` read.
    size_t unpack(u8 properties, u32 dictionary, std::span<const u8> in, std::vector<u8> &out, size_t most) {
        out.clear();
        if (properties >= 9 * 5 * 5 || in.size() < 5 || in[0] || !most) return 0;
        const u32 lc = properties % 9, lp = properties / 9 % 5, pb = properties / 45;
        const u32 position_mask = (1u << pb) - 1, literal_mask = (1u << lp) - 1;
        literal.assign(size_t{0x300} << (lc + lp), HALF);
        is_match.fill(HALF), is_rep0_long.fill(HALF), is_rep.fill(HALF), is_rep_g0.fill(HALF), is_rep_g1.fill(HALF), is_rep_g2.fill(HALF);
        for (auto &slots : distance_slot) slots.fill(HALF);
        distance_low.fill(HALF), distance_align.fill(HALF);
        for (lengths *l : {&match_lengths, &rep_lengths}) {
            l->choice = l->choice2 = HALF, l->high.fill(HALF);
            for (auto &low : l->low) low.fill(HALF);
            for (auto &mid : l->mid) mid.fill(HALF);
        }
        p = in.data() + 5, end = in.data() + in.size(), dry = false;
        code = u32{in[1]} << 24 | u32{in[2]} << 16 | u32{in[3]} << 8 | in[4], range = 0xffffffff;
        out.resize(std::min<size_t>(most, 4u << 10));
        size_t n = 0;
        const auto room = [&] {
            if (n < out.size()) return true;
            if (n >= most) return false;
            out.resize(std::min(most, out.size() * 2));
            return true;
        };
        u32 rep0 = 0, rep1 = 0, rep2 = 0, rep3 = 0, state = 0;
        for (;;) {
            const u32 position = static_cast<u32>(n) & position_mask;
            if (!bit(is_match[state << 4 | position])) {
                u16 *const probs = &literal[size_t{0x300} * (((static_cast<u32>(n) & literal_mask) << lc) + ((n ? out[n - 1] : 0) >> (8 - lc)))];
                u32 symbol = 1;
                if (state >= 7) {
                    // After a match: the byte at its distance leads, bit by bit, until the two part.
                    u32 matched = out[n - rep0 - 1];
                    do {
                        const u32 expected = matched >> 7 & 1;
                        matched <<= 1;
                        const u32 b = bit(probs[((1 + expected) << 8) + symbol]);
                        symbol = symbol << 1 | b;
                        if (expected != b) break;
                    } while (symbol < 0x100);
                }
                while (symbol < 0x100) symbol = symbol << 1 | bit(probs[symbol]);
                if (dry || !room()) break;
                out[n++] = static_cast<u8>(symbol);
                state = state < 4 ? 0 : state < 10 ? state - 3 : state - 6;
                continue;
            }
            u32 length;
            if (bit(is_rep[state])) {
                if (!n) break;
                if (!bit(is_rep_g0[state])) {
                    if (!bit(is_rep0_long[state << 4 | position])) {
                        if (dry || !room()) break;
                        out[n] = out[n - rep0 - 1], ++n;
                        state = state < 7 ? 9 : 11;
                        continue;
                    }
                } else {
                    u32 distance;
                    if (!bit(is_rep_g1[state])) distance = rep1;
                    else {
                        if (!bit(is_rep_g2[state])) distance = rep2;
                        else distance = rep3, rep3 = rep2;
                        rep2 = rep1;
                    }
                    rep1 = rep0, rep0 = distance;
                }
                length = length_of(rep_lengths, position);
                state = state < 7 ? 8 : 11;
            } else {
                rep3 = rep2, rep2 = rep1, rep1 = rep0;
                length = length_of(match_lengths, position);
                state = state < 7 ? 7 : 10;
                const u32 slot = tree(distance_slot[std::min(length, 3u)].data(), 6);
                if (slot < 4) rep0 = slot;
                else {
                    const u32 direct_bits = (slot >> 1) - 1;
                    rep0 = (2 | (slot & 1)) << direct_bits;
                    if (slot < 14) rep0 += reversed(&distance_low[rep0 - slot], direct_bits);
                    else rep0 += direct(direct_bits - 4) << 4, rep0 += reversed(distance_align.data(), 4);
                }
                // (FFFFFFFFh is the end mark.)
                if (rep0 >= n || rep0 >= dictionary) break;
            }
            if (dry) break;
            bool full = false;
            for (length += 2; length && !(full = !room()); --length) out[n] = out[n - rep0 - 1], ++n;
            if (full) break;
        }
        out.resize(n);
        return static_cast<size_t>(p - in.data());
    }

private:
    static constexpr u16 HALF = 1024;
    struct lengths {
        u16 choice, choice2;
        std::array<std::array<u16, 8>, 16> low, mid;
        std::array<u16, 256> high;
    };

    // Past the end of `in`: zeros, and what was decoded with them is not kept.
    u32 next() {
        if (p < end) return *p++;
        dry = true;
        return 0;
    }
    // (A byte is read where a bit needs it, not behind the bit before: a stream's last bits need none past its end.)
    u32 bit(u16 &prob) {
        if (range < 1u << 24) range <<= 8, code = code << 8 | next();
        const u32 bound = (range >> 11) * prob;
        if (code < bound) {
            range = bound, prob = static_cast<u16>(prob + ((2048 - prob) >> 5));
            return 0;
        }
        range -= bound, code -= bound, prob = static_cast<u16>(prob - (prob >> 5));
        return 1;
    }
    u32 direct(u32 bits) {
        u32 value = 0;
        while (bits--) {
            if (range < 1u << 24) range <<= 8, code = code << 8 | next();
            range >>= 1, code -= range;
            const u32 under = 0 - (code >> 31);
            code += range & under;
            value = (value << 1) + under + 1;
        }
        return value;
    }
    u32 tree(u16 *probs, u32 bits) {
        u32 m = 1;
        for (u32 i = 0; i < bits; ++i) m = m << 1 | bit(probs[m]);
        return m - (1u << bits);
    }
    u32 reversed(u16 *probs, u32 bits) {
        u32 m = 1, value = 0;
        for (u32 i = 0; i < bits; ++i) {
            const u32 b = bit(probs[m]);
            m = m << 1 | b, value |= b << i;
        }
        return value;
    }
    u32 length_of(lengths &l, u32 position) {
        if (!bit(l.choice)) return tree(l.low[position].data(), 3);
        if (!bit(l.choice2)) return 8 + tree(l.mid[position].data(), 3);
        return 16 + tree(l.high.data(), 8);
    }

    std::vector<u16> literal;
    std::array<u16, 12 << 4> is_match{}, is_rep0_long{};
    std::array<u16, 12> is_rep{}, is_rep_g0{}, is_rep_g1{}, is_rep_g2{};
    std::array<std::array<u16, 64>, 4> distance_slot{};
    std::array<u16, 115> distance_low{};
    std::array<u16, 16> distance_align{};
    lengths match_lengths{}, rep_lengths{};
    const u8 *p{}, *end{};
    u32 code{}, range{};
    bool dry{};
};
