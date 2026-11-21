#include "nvxx.h"
#include "regs.h"

namespace NVxx {
namespace {
constexpr i32 pfb_index(u32 offset) {
    switch (offset) {
        case 0x100200: return 0;
        case 0x100330: return 1;
        case 0x10032c: return 2;
        case 0x100328: return 3;
        case 0x100338: return 4;
        case 0x1002d4: return 5;
        case 0x1002c4: return 6;
        case 0x1002cc: return 7;
        case 0x1002c0: return 8;
        case 0x1002c8: return 9;
        case 0x1002d0: return 10;
        case 0x100210: return 11;
        case 0x100228: return 12;
        case 0x100204: return 13;
        default: return -1;
    }
}

static_assert([] {
    for (u32 n = 0; n < core::pfb_boot_offsets.size(); ++n)
        if (pfb_index(core::pfb_boot_offsets[n]) != static_cast<i32>(n)) return false;
    return true;
}());
}

bool core::pfb_read(u32 offset, u8 width, u32 &value) const {
    if (width != 4) return false;
    if ((offset >= 0x100240 && offset < 0x1002c0) || (offset >= 0x100300 && offset < 0x100320) || offset == 0x100324)
        return pfb.tiles.read(offset - 0x100240, value);
    if (offset == regs::PFB_MEM_AMOUNT) {
        value = memory_size;
        return true;
    }
    if (offset == regs::PFB_NVM) {
        value = pfb.protection;
        return true;
    }
    if (offset == regs::PFB_WBC) {
        value = 0;
        return true;
    }
    const i32 slot = pfb_index(offset);
    if (slot < 0 || !(pfb.written & (1u << slot))) return false;
    value = pfb.controls[slot];
    return true;
}

bool core::pfb_write(u32 offset, u8 width, u32 value) {
    if (width != 4) return false;
    if ((offset >= 0x100240 && offset < 0x1002c0) || (offset >= 0x100300 && offset < 0x100320) || offset == 0x100324)
        return pfb.tiles.write(offset - 0x100240, value);
    if (offset == regs::PFB_MEM_AMOUNT) return true; // installed RAM is read-only
    if (offset == regs::PFB_WBC) return true; // write-back fence
    if (offset == regs::PFB_NVM) {
        if (value & ~0xf1u) return false;
        pfb.protection = value;
        return true;
    }
    const i32 slot = pfb_index(offset);
    if (slot < 0) return false;
    pfb.controls[slot] = value;
    pfb.written |= 1u << slot;
    return true;
}

}
