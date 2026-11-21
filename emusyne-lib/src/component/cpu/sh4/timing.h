#pragma once
// Table 8.1 instruction groups MT/EX/BR/LS/FE/CO. Table 8.2: a pair dual-issues iff neither is CO
// and the groups differ, except MT+MT, which also pairs.

#include <cstring>
#include "helpers/int.h"
#include "timing_table.h"

namespace SH4 {

enum : u32 { SH4_TG_MT = 0, SH4_TG_EX, SH4_TG_BR, SH4_TG_LS, SH4_TG_FE, SH4_TG_CO };

inline u16 sh4_timing_attr[4][65536];

inline void sh4_timing_build() {
    static bool built = false;
    if (built) return;
    built = true;
    auto apply = [](u16 *attrs, const sh4_timing_row &row) {
        u32 mask = 0, val = 0;
        for (u32 i = 0; i < 16; i++) {
            char pattern_char = row.pattern[i];
            u32 bit = 15 - i;
            if (pattern_char == '0' || pattern_char == '1') {
                mask |= 1u << bit;
                if (pattern_char == '1') val |= 1u << bit;
            }
        }
        u16 packed = static_cast<u16>(row.issue | (row.group << 8) | (row.is_mem << 11));
        for (u32 op = 0; op < 65536; op++)
            if ((op & mask) == val) attrs[op] = packed;
    };
    u16 default_attrs = 1 | (SH4_TG_CO << 8);
    for (u32 op = 0; op < 65536; op++) sh4_timing_attr[0][op] = default_attrs;
    for (const auto &r : sh4_timing_rows) apply(sh4_timing_attr[0], r);
    for (u32 s = 1; s < 4; s++) memcpy(sh4_timing_attr[s], sh4_timing_attr[0], sizeof sh4_timing_attr[0]);
    for (const auto &o : sh4_timing_ovrs) apply(sh4_timing_attr[o.szpr], o.row);
}

constexpr u32 SH4_TIMING_MEMOPS_CAP = 3;
inline u32 sh4_timing_mem_cost(bool mmu) { return mmu ? 5 : 2; }

// Table 8.2: a formed pair closes, the next instruction starts serial.
struct sh4_timing_state {
    u8 last_unit = SH4_TG_CO;
    u8 memops = 0;
    void reset() {
        last_unit = SH4_TG_CO;
        memops = 0;
    }

    u32 step(u16 attrs, bool mmu) {
        u32 cycles = 0, unit = (attrs >> 8) & 7;
        if ((attrs >> 11) & 1 && memops < SH4_TIMING_MEMOPS_CAP) {
            memops++;
            cycles += sh4_timing_mem_cost(mmu);
        }
        if (last_unit == SH4_TG_CO || unit == SH4_TG_CO || (last_unit == unit && unit != SH4_TG_MT)) {
            last_unit = static_cast<u8>(unit);
            cycles += attrs & 0xFF;
        } else {
            last_unit = SH4_TG_CO;
        }
        return cycles;
    }
};

inline u32 sh4_timing_block_cycles(const u16 *ops, u32 count, u8 slice, bool mmu) {
    sh4_timing_state timing;
    const u16 *timing_attrs = sh4_timing_attr[slice & 3];
    u32 cycles = 0;
    for (u32 i = 0; i < count; i++) cycles += timing.step(timing_attrs[ops[i]], mmu);
    return cycles ? cycles : 1;
}

} // namespace SH4
