#include "debug_registers.h"

namespace NVxx {
i32 graphics_control::index(u32 offset) {
    switch (offset) {
        case 0x084: return debug1;
        case 0x08c: return debug3;
        case 0x090: return debug4;
        case 0x094: return debug5;
        case 0x880: return debug7;
        case 0x098: return tuning_098;
        case 0x09c: return tuning_09c;
        case 0xb80: return tuning_b80;
        case 0xb84: return tuning_b84;
        case 0xb88: return tuning_b88;
        default: return -1;
    }
}

bool graphics_control::read(u32 offset, u32 &value) const {
    if (offset == 0x080) {
        if (!reset_released) return false;
        value = 0;
        return true;
    }
    const i32 slot = index(offset);
    if (slot < 0 || !(written & (1u << slot))) return false;
    value = values[slot];
    return true;
}

bool graphics_control::write(u32 offset, u32 value) {
    if (offset == 0x080) {
        // Zero releases the reset controls after PMC reset. Nonzero requests
        // selective index/vertex/CAS reset.
        if (value) return false;
        reset_released = true;
        return true;
    }
    const i32 slot = index(offset);
    if (slot < 0) return false;
    // DEBUG_1 bit24 invalidates vertex caches.
    if (offset == 0x084 && (value & 0x01000000)) return false;
    values[slot] = value;
    written |= 1u << slot;
    return true;
}
}
