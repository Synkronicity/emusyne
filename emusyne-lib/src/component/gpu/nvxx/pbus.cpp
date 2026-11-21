#include "nvxx.h"
#include "regs.h"

namespace NVxx {
namespace {
constexpr i32 pbus_index(u32 offset) {
    switch (offset) {
        case 0x10b0: return 0;
        case 0x10cc: return 1;
        case 0x10b8: return 2;
        case 0x10d4: return 3;
        case 0x10b4: return 4;
        case 0x10bc: return 5;
        case 0x10c4: return 6;
        case 0x10c8: return 7;
        case 0x10d8: return 8;
        case 0x10dc: return 9;
        case 0x10e8: return 10;
        case 0x1220: return 11;
        case 0x1228: return 12;
        case 0x1264: return 13;
        case 0x1210: return 14;
        case 0x1214: return 15;
        case 0x122c: return 16;
        case 0x1230: return 17;
        case 0x1234: return 18;
        case 0x1238: return 19;
        case 0x123c: return 20;
        case 0x1240: return 21;
        case 0x1244: return 22;
        case 0x1248: return 23;
        case 0x124c: return 24;
        case 0x1250: return 25;
        case 0x1218: return 26;
        default: return -1;
    }
}

static_assert([] {
    for (u32 n = 0; n < core::pbus_boot_offsets.size(); ++n)
        if (pbus_index(core::pbus_boot_offsets[n]) != static_cast<i32>(n)) return false;
    return true;
}());
}

bool core::pbus_read(u32 offset, u8 width, u32 &value) const {
    if (offset == regs::PBUS_CALIBRATION_SAMPLE) {
        constexpr i32 enable = pbus_index(regs::PBUS_CALIBRATION_ENABLE);
        constexpr i32 select = pbus_index(regs::PBUS_CALIBRATION_SELECT);
        constexpr u32 initialized = (1u << enable) | (1u << select);
        if (width != 4 || (pbus.written & initialized) != initialized ||
            pbus.controls[enable] != 0x000f0f0f ||
            (pbus.controls[select] & ~7u) != 0x00040000) return false;
        if (model.calibration_samples.size() < 8) return false;
        value = model.calibration_samples[pbus.controls[select] & 7];
        return true;
    }
    const i32 slot = pbus_index(offset);
    if (width != 4 || slot < 0 || !(pbus.written & (1u << slot))) return false;
    value = pbus.controls[slot];
    return true;
}

bool core::pbus_write(u32 offset, u8 width, u32 value) {
    const i32 slot = pbus_index(offset);
    if (width != 4 || slot < 0) return false;
    pbus.controls[slot] = value;
    pbus.written |= 1u << slot;
    return true;
}

bool core::pstraps_read(u32 offset, u8 width, u32 &value) const {
    if (width != 4 || offset != regs::PSTRAPS_CONFIG) return false;
    value = straps.overridden ? straps.value : board_straps;
    return true;
}

bool core::pstraps_write(u32 offset, u8 width, u32 value) {
    if (width != 4 || offset != regs::PSTRAPS_CONFIG) return false;
    straps.overridden = value & regs::strap_override;
    straps.value = straps.overridden ? value : board_straps;
    return true;
}
}
