#pragma once
#include <algorithm>
#include <array>
#include <cstring>
#include <span>
#include <utility>
#include <vector>

#include "helpers/int.h"

// LZX, unpacked, as the Xbox 360 packs its files with it: frames of 32 KB unpacked, each behind its packed bytes (a big-endian u16);
// one of another size behind FFh, its unpacked bytes and its packed ones (u16 each). The window goes on from frame to frame.
struct lzx {
    explicit lzx(u32 window_bits = 17) : slots(window_bits == 21 ? 50 : window_bits == 20 ? 42 : 2 * window_bits) {
        for (u32 i = 0, at = 0; i < extra.size(); ++i) {
            extra[i] = static_cast<u8>(i < 4 ? 0 : std::min(17u, i / 2 - 1));
            base[i] = at;
            at += 1u << extra[i];
        }
    }

    // `in`'s frames into `out`, whole: false where they are not LZX or do not fill it.
    [[nodiscard]] bool unpack(std::span<const u8> in, std::span<u8> out) {
        main_len.fill(0), length_len.fill(0);
        r0 = r1 = r2 = 1, left = type = 0, first = true;
        o = out.data(), size = out.size(), pos = 0;
        for (size_t at = 0; pos < size;) {
            if (at + 2 > in.size()) return false;
            size_t frame = 0x8000, bytes;
            if (in[at] == 0xff) {
                if (at + 5 > in.size()) return false;
                frame = in[at + 1] << 8 | in[at + 2], bytes = in[at + 3] << 8 | in[at + 4], at += 5;
            } else
                bytes = in[at] << 8 | in[at + 1], at += 2;
            if (!bytes || !frame || at + bytes > in.size()) return false;
            p = in.data() + at, end = p + bytes, held = 0, have = 0, at += bytes;
            if (!run(std::min(frame, size - pos))) return false;
        }
        return true;
    }

private:
    static constexpr u32 MAIN = 256 + 8 * 50, LENGTHS = 249, NONE = ~0u;
    // Canonical codes of up to 16 bits: the short ones by a table, the rest by their first code of each length.
    struct table {
        static constexpr u32 QUICK = 11;
        std::array<u16, 1 << QUICK> quick;
        std::array<u8, 1 << QUICK> quick_len;
        std::array<u32, 18> from, first_at, limit;
        std::vector<u16> order;
        bool make(const u8 *len, u32 n) {
            std::array<u32, 18> count{};
            for (u32 i = 0; i < n; ++i) ++count[len[i]];
            count[0] = 0;
            u32 code = 0, at = 0;
            for (u32 l = 1; l <= 16; ++l) {
                code = (code + count[l - 1]) << 1;
                from[l] = code, first_at[l] = at, limit[l] = code + count[l];
                at += count[l];
                if (limit[l] > (1u << l)) return false;
            }
            order.assign(at, 0);
            auto next = first_at;
            for (u32 i = 0; i < n; ++i)
                if (len[i]) order[next[len[i]]++] = static_cast<u16>(i);
            quick_len.fill(0);
            for (u32 l = 1; l <= QUICK; ++l)
                for (u32 c = 0; c < count[l]; ++c)
                    for (u32 k = (from[l] + c) << (QUICK - l), e = k + (1u << (QUICK - l)); k < e; ++k)
                        quick[k] = order[first_at[l] + c], quick_len[k] = static_cast<u8>(l);
            return true;
        }
    };

    void fill() {
        while (have <= 32) {
            const u32 w = p + 1 < end ? p[0] | p[1] << 8 : 0;
            p += 2;
            held |= static_cast<u64>(w) << (48 - have);
            have += 16;
        }
    }
    u32 take(u32 n) {
        if (!n) return 0;
        if (have < n) fill();
        const u32 v = static_cast<u32>(held >> (64 - n));
        held <<= n, have -= n;
        return v;
    }
    u32 symbol(const table &t) {
        if (have < 16) fill();
        const u32 k = static_cast<u32>(held >> (64 - table::QUICK));
        if (const u32 l = t.quick_len[k]) {
            held <<= l, have -= l;
            return t.quick[k];
        }
        for (u32 l = table::QUICK + 1; l <= 16; ++l)
            if (const u32 c = static_cast<u32>(held >> (64 - l)); c < t.limit[l] && c >= t.from[l]) {
                held <<= l, have -= l;
                return t.order[t.first_at[l] + c - t.from[l]];
            }
        return NONE;
    }
    // Code lengths as differences to the last block's, themselves packed.
    bool read_lengths(u8 *len, u32 at, u32 to) {
        std::array<u8, 20> l;
        for (u8 &x : l) x = static_cast<u8>(take(4));
        if (!pre.make(l.data(), 20)) return false;
        while (at < to) {
            u32 s = symbol(pre), n = 1;
            u8 v = 0;
            if (s == NONE) return false;
            if (s == 17) n = take(4) + 4;
            else if (s == 18) n = take(5) + 20;
            else {
                if (s == 19) {
                    n = take(1) + 4;
                    if ((s = symbol(pre)) > 16) return false;
                }
                v = static_cast<u8>((len[at] + 17 - s) % 17);
            }
            if (at + n > to) return false;
            while (n--) len[at++] = v;
        }
        return true;
    }
    bool block() {
        type = take(3), left = take(16) << 8, left |= take(8);
        if (type == 2) {
            std::array<u8, 8> l;
            for (u8 &x : l) x = static_cast<u8>(take(3));
            if (!aligned.make(l.data(), 8)) return false;
        }
        if (type == 1 || type == 2)
            return read_lengths(main_len.data(), 0, 256) && read_lengths(main_len.data(), 256, 256 + 8 * slots) && mains.make(main_len.data(), 256 + 8 * slots) &&
                   read_lengths(length_len.data(), 0, LENGTHS) && lengths.make(length_len.data(), LENGTHS);
        if (type != 3) return false;
        // Bytes as they are: from the next 16-bit word on (a whole one further where it is at one), behind the three last distances.
        take(have & 15 ? have & 15 : 16);
        p -= have / 8, held = 0, have = 0;
        if (p + 12 > end) return false;
        for (u32 *r : {&r0, &r1, &r2}) std::memcpy(r, p, 4), p += 4;
        return true;
    }
    bool run(size_t frame) {
        const size_t to = pos + frame;
        if (std::exchange(first, false) && take(1)) take(32); // (x86 calls translated: not for a PowerPC's files)
        while (pos < to) {
            if (!left && !block()) return false;
            if (type == 3) {
                if (p >= end) return false;
                const size_t n = std::min<size_t>({left, to - pos, static_cast<size_t>(end - p)});
                if (!n) return false;
                std::memcpy(o + pos, p, n);
                p += n + (left == n && (left & 1)), pos += n, left -= static_cast<u32>(n);
                continue;
            }
            while (left && pos < to) {
                if (p > end + 16) return false; // past its bytes: not LZX
                u32 s = symbol(mains);
                if (s == NONE) return false;
                if (s < 256) {
                    o[pos++] = static_cast<u8>(s), --left;
                    continue;
                }
                s -= 256;
                u32 n = s & 7, d;
                if (n == 7) {
                    const u32 more = symbol(lengths);
                    if (more == NONE) return false;
                    n += more;
                }
                n += 2;
                if (const u32 slot = s >> 3; slot == 0) d = r0;
                else if (slot == 1) d = r1, r1 = r0, r0 = d;
                else if (slot == 2) d = r2, r2 = r0, r0 = d;
                else {
                    const u32 e = extra[slot];
                    d = base[slot] - 2;
                    if (type == 2 && e >= 3) {
                        d += take(e - 3) << 3;
                        const u32 low = symbol(aligned);
                        if (low == NONE) return false;
                        d += low;
                    } else
                        d += take(e);
                    r2 = r1, r1 = r0, r0 = d;
                }
                if (d > pos || n > left || pos + n > size) return false;
                for (u8 *w = o + pos, *e = w + n; w < e; ++w) *w = w[-static_cast<ptrdiff_t>(d)];
                pos += n, left -= n;
            }
        }
        return p - have / 8 <= end + (type == 3); // (the byte behind an odd number of them may be missing)
    }

    u32 slots;
    std::array<u8, 51> extra;
    std::array<u32, 51> base;
    std::array<u8, MAIN> main_len{};
    std::array<u8, LENGTHS> length_len{};
    table mains, lengths, aligned, pre;
    u32 r0{}, r1{}, r2{}, left{}, type{};
    bool first{};
    u8 *o{};
    size_t size{}, pos{};
    const u8 *p{}, *end{};
    u64 held{};
    u32 have{};
};
