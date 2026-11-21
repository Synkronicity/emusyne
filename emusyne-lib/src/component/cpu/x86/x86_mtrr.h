#pragma once
#include <array>
#include "helpers/int.h"

namespace X86 {
// Hardware RESET clears E/V.
struct mtrr_state {
    static constexpr u64 capability = 0x508; // Eight variable pairs, fixed ranges, WC.
    static constexpr u64 address_mask = 0x0000000ffffff000ull; // P6: 36 bits.
    static constexpr u32 fixed_msr[11]{0x250, 0x258, 0x259, 0x268, 0x269, 0x26a,
                                      0x26b, 0x26c, 0x26d, 0x26e, 0x26f};
    std::array<u64, 16> variable{};
    std::array<u64, 11> fixed{};
    u64 default_type{};

    static constexpr bool valid_type(u8 type) {
        return type == 0 || type == 1 || type == 4 || type == 5 || type == 6;
    }

    static constexpr i32 fixed_index(u32 msr) {
        if (msr == 0x250) return 0;
        if (msr >= 0x258 && msr <= 0x259) return 1 + msr - 0x258;
        if (msr >= 0x268 && msr <= 0x26f) return 3 + msr - 0x268;
        return -1;
    }

    bool read(u32 msr, u64 &value) const {
        if (msr == 0xfe) value = capability;
        else if (msr == 0x2ff) value = default_type;
        else if (msr >= 0x200 && msr <= 0x20f) value = variable[msr - 0x200];
        else if (const i32 n = fixed_index(msr); n >= 0) value = fixed[n];
        else return false;
        return true;
    }

    // #GP(0), including writes to the read-only capability MSR or absent registers.
    bool write(u32 msr, u64 value) {
        if (msr == 0x2ff) {
            if ((value & ~0xcffull) || !valid_type(static_cast<u8>(value))) return false;
            default_type = value;
        } else if (msr >= 0x200 && msr <= 0x20f) {
            const bool mask = msr & 1;
            const u64 allowed = address_mask | (mask ? 0x800 : 0xff);
            if ((value & ~allowed) || (!mask && !valid_type(static_cast<u8>(value)))) return false;
            variable[msr - 0x200] = value;
        } else if (const i32 n = fixed_index(msr); n >= 0) {
            for (u32 byte = 0; byte < 8; ++byte)
                if (!valid_type(static_cast<u8>(value >> (byte * 8)))) return false;
            fixed[n] = value;
        } else return false;
        return true;
    }
    bool operator==(const mtrr_state &) const = default;
};
}
