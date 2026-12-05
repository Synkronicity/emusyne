#include "debug_registers.h"
#include "helpers/report_unmodelled.h"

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
        value = debug0;
        return true;
    }
    const i32 slot = index(offset);
    if (slot < 0 || !(written & (1u << slot))) return false;
    value = values[slot];
    return true;
}

bool graphics_control::write(u32 offset, u32 value) {
    if (offset == 0x080) {
        // Zero releases the reset controls after PMC reset. Bits 16-18 request a selective reset of the index,
        // vertex and CAS state, as the Xbox kernel's and nxdk's context-switch handlers do before loading a 3D
        // context (and write zero after): pipeline state that does not outlive a method here.
        if (value & ~0x70000u) return false;
        if (value) report_unmodelled("NV2A", "PGRAPH DEBUG_0 selective index/vertex/CAS reset (no state of ours known to need it)");
        else reset_released = true;
        debug0 = value;
        return true;
    }
    const i32 slot = index(offset);
    if (slot < 0) return false;
    // DEBUG_1 bit 24 invalidates the vertex cache (the context-switch handlers set it before a load): vertices are
    // read from memory for each draw here, so there is nothing cached; it reads back clear.
    if (offset == 0x084) value &= ~0x01000000u;
    values[slot] = value;
    written |= 1u << slot;
    return true;
}
}
