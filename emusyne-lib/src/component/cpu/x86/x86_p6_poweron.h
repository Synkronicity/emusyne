#pragma once

#include "helpers/int.h"

namespace X86 {

// P6 EBL_CR_POWERON (MSR 2Ah). The ratio field is latched from pins at RESET.
struct p6_poweron_state {
    static constexpr u32 ratio_shift = 22;
    static constexpr u32 ratio_mask = 0xFu << ratio_shift;
    static constexpr u32 bus_shift = 18;
    static constexpr u32 bus_mask = 0x3u << bus_shift;
    static constexpr u32 writable_mask = (1u << 26) | 0xDEu;
    static constexpr u32 default_writable = 1u << 26; // Pentium II/III standby default

    // Ratio is expressed in half-units: 9 means core clock = 4.5 * bus clock.
    // Code 12 is an alternate 2x encoding.
    static constexpr u8 ratio_half_units[16] = {
        10, 6, 8, 4, 11, 7, 9, 5, 0, 14, 16, 12, 4, 15, 3, 13
    };

    u8 ratio_code{1}; // 3x P6 strap
    u8 bus_code{}; // Later P6: 00=66, 10=100, 01=133 MHz.
    u32 writable{default_writable};

    [[nodiscard]] constexpr u64 read() const {
        return (static_cast<u32>(ratio_code) << ratio_shift) |
            (static_cast<u32>(bus_code) << bus_shift) | writable;
    }

    [[nodiscard]] constexpr bool configure(u32 core_mhz, u32 bus_mhz) {
        if (!core_mhz || !bus_mhz) return false;
        const u8 next_bus = bus_mhz == 66 ? 0 : bus_mhz == 100 ? 2 :
                            bus_mhz == 133                                   ? 1 : 0xff;
        if (next_bus == 0xff) return false;
        for (u8 code = 0; code < 16; ++code) {
            const u8 half = ratio_half_units[code];
            if (half && 2ull * core_mhz == static_cast<u64>(half) * bus_mhz) {
                ratio_code = code;
                bus_code = next_bus;
                return true;
            }
        }
        return false;
    }

    // CPU RESET restores software-controlled bits while preserving the board's
    // physical clock-ratio wiring, including across a warm reset.
    constexpr void reset() { writable = default_writable; }

    // WRMSR updates only documented R/W bits. A changed read-only pin value
    // has no effect; setting any truly reserved bit is invalid.
    [[nodiscard]] constexpr bool write(u64 next) {
        constexpr u64 recognized = static_cast<u64>(writable_mask | ratio_mask | bus_mask);
        if (next & ~recognized) return false;
        writable = static_cast<u32>(next) & writable_mask;
        return true;
    }

    bool operator==(const p6_poweron_state &) const = default;
};

static_assert(p6_poweron_state::ratio_half_units[6] == 9);

} // namespace X86
