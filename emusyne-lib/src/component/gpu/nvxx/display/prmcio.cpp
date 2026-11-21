#include "prmcio.h"

namespace NVxx {
bool crtc_registers::read_index(u8 selected, u8 &value) const {
    if (selected == 0x1f) {
        value = unlocked ? 3 : 0;
        return true;
    }
    // Locked extension reads are inaccessible; writes to supported locked controls are inert.
    if (!unlocked) return false;
    switch (selected) {
        case 0x1b: if (!fifo_control_written) return false; value = fifo_control; return true;
        case 0x20: if (!fifo_low_water_written) return false; value = fifo_low_water; return true;
        case 0x52: value = tv_latency; return true;
        default: value = extended[selected]; return true;
    }
}

bool crtc_registers::write_index(u8 selected, u8 value) {
    if (selected == 0x1f) {
        if (value != 0x57 && value != 0x99) return false;
        unlocked = value == 0x57;
        return true;
    }
    if (!unlocked)
        return selected == 0x1b || selected == 0x20 || selected == 0x52 || selected >= 0x19;
    switch (selected) {
        case 0x1b: fifo_control = value; fifo_control_written = true; return true;
        case 0x20: fifo_low_water = value; fifo_low_water_written = true; return true;
        case 0x52: tv_latency = value; return true;
        default: extended[selected] = value; return true;
    }
}

bool crtc_registers::read(u32 offset, u8 width, u32 &value) const {
    const bool selector = offset == 0x3d4 || offset == 0x3b4;
    const bool data = offset == 0x3d5 || offset == 0x3b5;
    if (width == 1 && selector) {
        value = index;
        return true;
    }
    if ((width == 1 && data) || (width == 2 && selector)) {
        u8 byte;
        if (!read_index(index, byte)) return false;
        value = width == 1 ? byte : static_cast<u32>(index) | (static_cast<u32>(byte) << 8);
        return true;
    }
    return false;
}

bool crtc_registers::write(u32 offset, u8 width, u32 value) {
    const bool selector = offset == 0x3d4 || offset == 0x3b4;
    const bool data = offset == 0x3d5 || offset == 0x3b5;
    if (width == 1 && selector) {
        index = static_cast<u8>(value);
        return true;
    }
    if (width == 1 && data) return write_index(index, static_cast<u8>(value));
    if (width == 2 && selector) {
        if (!write_index(static_cast<u8>(value), static_cast<u8>(value >> 8))) return false;
        index = static_cast<u8>(value);
        return true;
    }
    return false;
}
}
