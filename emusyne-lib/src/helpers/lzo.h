#pragma once
#include <algorithm>
#include <span>

#include "helpers/int.h"

// LZO1X, unpacked: one block with its end mark, as Unreal Engine 3 packs each 128 KB of a package.
struct lzo1x {
    // `in` into `out`, whole: false where it is not LZO1X or does not fill `out` exactly.
    [[nodiscard]] static bool unpack(std::span<const u8> in, std::span<u8> out) {
        size_t ip = 0, op = 0;
        const size_t in_end = in.size(), out_end = out.size();
        const auto literals = [&](size_t n) {
            if (n > in_end - ip || n > out_end - op) return false;
            for (; n; --n) out[op++] = in[ip++];
            return true;
        };
        const auto match = [&](size_t distance, size_t n) {
            if (distance > op || n > out_end - op) return false;
            for (; n; --n, ++op) out[op] = out[op - distance];
            return true;
        };
        // (A length of 0 goes on: 255 for each 0 byte, then `base` and the byte behind them.)
        const auto longer = [&](size_t &n, size_t base) {
            while (ip < in_end && !in[ip]) n += 255, ++ip;
            if (ip >= in_end) return false;
            n += base + in[ip++];
            return true;
        };
        // The literals copied just before an instruction choose what one under 16 is: none, a run of them; 1 to 3, a match of
        // 2 bytes nearby; a run (4 here), a match of 3 bytes from 2 KB back.
        size_t state = 0;
        if (in_end && in[0] > 17) {
            const size_t n = in[ip++] - 17u;
            if (!literals(n)) return false;
            state = std::min<size_t>(n, 4);
        }
        for (;;) {
            if (ip >= in_end) return false;
            const size_t t = in[ip++];
            if (t < 16) {
                if (!state) {
                    size_t n = t;
                    if (!n && !longer(n, 15)) return false;
                    if (!literals(n + 3)) return false;
                    state = 4;
                    continue;
                }
                if (ip >= in_end) return false;
                const size_t b = in[ip++];
                if (!(state == 4 ? match(0x801 + (t >> 2) + (b << 2), 3) : match(1 + (t >> 2) + (b << 2), 2))) return false;
                state = t & 3;
            } else if (t >= 64) {
                if (ip >= in_end) return false;
                const size_t b = in[ip++];
                if (!match(1 + ((t >> 2) & 7) + (b << 3), (t >> 5) + 1)) return false;
                state = t & 3;
            } else {
                const bool distant = t < 32; // (16 KB back and more)
                size_t n = t & (distant ? 7 : 31);
                if (!n && !longer(n, distant ? 7 : 31)) return false;
                if (in_end - ip < 2) return false;
                const size_t distance = (in[ip] >> 2) + (size_t{in[ip + 1]} << 6) + (distant ? (t & 8) << 11 : 0);
                state = in[ip] & 3;
                ip += 2;
                if (distant && !distance) return op == out_end; // the end mark
                if (!match(distance + (distant ? 0x4000 : 1), n + 2)) return false;
            }
            if (state && !literals(state)) return false;
        }
    }
};
