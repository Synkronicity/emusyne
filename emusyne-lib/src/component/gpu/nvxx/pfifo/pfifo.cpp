#include "pfifo.h"

namespace NVxx {
bool fifo::read(u32 offset, u8 width, u32 &value) const {
    if (width != 1 && width != 2 && width != 4) return false;
    if ((width == 2 && (offset & 1)) || (width == 4 && (offset & 3))) return false;
    u32 word = 0;
    switch (offset) {
        case 0x100: word = pending; break;
        case 0x140: word = enable; break;
        case 0x210: if (!(configured & 1)) return false; word = ramht; break;
        case 0x214: if (!(configured & 2)) return false; word = ramfc; break;
        case 0x218: if (!(configured & 4)) return false; word = ramro; break;
        case 0x40: word = delay; break;
        case 0x44: word = dma_timeslice; break;
        case 0x4c: word = timeslice; break;
        default: if (!cache.read(offset, word)) return false;
    }
    value = width == 4 ? word : width == 2 ? (word >> ((offset & 2) * 8)) & 0xffff : (word >> ((offset & 3) * 8)) & 0xff;
    return true;
}

bool fifo::write(u32 offset, u8 width, u32 value) {
    if (width != 4) return false;
    switch (offset) {
        case 0x100: pending &= ~(value & interrupt_mask); return true;
        case 0x140: enable = value & interrupt_mask; return true;
        case 0x40: if (value & ~0x3ffu) return false; delay = value; return true;
        case 0x44: if (value & ~0x0101ffffu) return false; dma_timeslice = value; return true;
        case 0x4c: if (value & ~0x1fffffu) return false; timeslice = value; return true;
        case 0x210:
            if (value & ~0x030301f0u) return false;
            ramht = value;
            configured |= 1;
            return true;
        case 0x214:
            // NV2A uses additional high context-configuration bits.
            if (value & ~0x00ff01fcu) return false;
            ramfc = value;
            configured |= 2;
            return true;
        case 0x218:
            if (value & ~0x000101feu) return false;
            ramro = value;
            configured |= 4;
            return true;
        default: return cache.write(offset, value);
    }
}
}
