#pragma once
#include "helpers/int.h"

namespace X86 {
// The P6-specific MSR table reserves bits 63:32, unlike later architectural 36-bit base layouts.
struct p6_apic_base_state {
    static constexpr u32 reset_value = 0xfee00900;
    static constexpr u64 valid_bits = 0xfffff900;
    u32 value{reset_value};
    bool enabled() const { return value & 0x800; }
    bool write(u64 next) {
        if (next & ~valid_bits) return false;
        // Once globally disabled, normal P6 APIC operation requires RESET.
        const u32 retained = value & 0x100;
        const u32 enable = (value & static_cast<u32>(next)) & 0x800;
        value = (static_cast<u32>(next) & 0xfffff000) | retained | enable;
        return true;
    }
    bool operator==(const p6_apic_base_state &) const = default;
};
}
