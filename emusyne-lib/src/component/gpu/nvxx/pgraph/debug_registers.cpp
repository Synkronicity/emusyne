#include "debug_registers.h"

namespace NVxx {
const std::array<u32 graphics_control::*, 10> graphics_control::fields{
    &graphics_control::debug1, &graphics_control::debug3, &graphics_control::debug4,
    &graphics_control::debug5, &graphics_control::debug7, &graphics_control::tuning_098,
    &graphics_control::tuning_09c, &graphics_control::tuning_b80,
    &graphics_control::tuning_b84, &graphics_control::tuning_b88};
i32 graphics_control::index(u32 offset) {
    switch (offset) {
        case 0x084: return 0;
        case 0x08c: return 1;
        case 0x090: return 2;
        case 0x094: return 3;
        case 0x880: return 4;
        case 0x098: return 5;
        case 0x09c: return 6;
        case 0xb80: return 7;
        case 0xb84: return 8;
        case 0xb88: return 9;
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
    value = this->*fields[slot];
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
    this->*fields[slot] = value;
    written |= 1u << slot;
    return true;
}
}
