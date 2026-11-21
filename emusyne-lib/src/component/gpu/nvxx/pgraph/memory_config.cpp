#include "memory_config.h"

namespace NVxx {
bool graphics_memory::read(u32 offset, u32 &value) const {
    if (offset < 0x80) return tiles.read(offset, value);
    if (offset < 0xa0) return tiles.read(offset + 0x40, value);
    switch (offset) {
        case 0xa0: return tiles.read(0xe4, value);
        case 0xa4: if (!(configured & 1)) return false; value = config0; return true;
        case 0xa8: if (!(configured & 2)) return false; value = config1; return true;
        default: return false;
    }
}

bool graphics_memory::write(u32 offset, u32 value) {
    if (offset < 0x80) return tiles.write(offset, value);
    if (offset < 0xa0) return tiles.write(offset + 0x40, value);
    switch (offset) {
        case 0xa0: return tiles.write(0xe4, value);
        case 0xa4: config0 = value; configured |= 1; return true;
        case 0xa8: config1 = value; configured |= 2; return true;
        default: return false;
    }
}
}
