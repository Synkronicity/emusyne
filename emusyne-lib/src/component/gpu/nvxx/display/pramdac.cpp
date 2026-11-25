#include "../nvxx.h"
#include "../regs.h"

namespace NVxx {
namespace {
u64 pll_frequency(const chip &model, u32 coefficient) {
    const u32 m = coefficient & 255, n = (coefficient >> 8) & 255, p = (coefficient >> 16) & 7;
    if (!m || !n) return 0;
    return model.crystal_numerator * n / (model.crystal_denominator * m * (1u << p));
}
}

bool core::pramdac_read(u32 offset, u8 width, u32 &value) const {
    if ((width != 1 && width != 2 && width != 4) || (offset & 3) + width > 4) return false;
    switch (offset & ~3u) {
        case regs::PRAMDAC_MPLL_COEFF: value = mpll.coefficient; break;
        case regs::PRAMDAC_VPLL_COEFF: value = vpll.coefficient; break;
        case regs::PRAMDAC_NVPLL_COEFF:
            if (!nvpll.coefficient_written) return false;
            value = nvpll.coefficient;
            break;
        case regs::PRAMDAC_PLL_COEFF_SELECT:
            if (!nvpll.select_written) return false;
            value = nvpll.select;
            break;
        case regs::PRAMDAC_PLL_TEST_COUNTER:
            // immediately-locked PLLs, including VPLL2
            value = 0xf8000000u;
            break;
        case regs::PRAMDAC_GENERAL_CONTROL: value = general_control; break;
        case regs::PRAMDAC_CURSOR_POSITION: value = cursor_position; break;
        case regs::PRAMDAC_FP_VDISPLAY_END: value = fp.vdisplay_end; break;
        case regs::PRAMDAC_FP_VTOTAL: value = fp.vtotal; break;
        case regs::PRAMDAC_FP_VCRTC: value = fp.vcrtc; break;
        case regs::PRAMDAC_FP_VSYNC_START: value = fp.vsync_start; break;
        case regs::PRAMDAC_FP_VSYNC_END: value = fp.vsync_end; break;
        case regs::PRAMDAC_FP_VVALID_START: value = fp.vvalid_start; break;
        case regs::PRAMDAC_FP_VVALID_END: value = fp.vvalid_end; break;
        case regs::PRAMDAC_FP_HDISPLAY_END: value = fp.hdisplay_end; break;
        case regs::PRAMDAC_FP_HTOTAL: value = fp.htotal; break;
        case regs::PRAMDAC_FP_HCRTC: value = fp.hcrtc; break;
        case regs::PRAMDAC_FP_HSYNC_START: value = fp.hsync_start; break;
        case regs::PRAMDAC_FP_HSYNC_END: value = fp.hsync_end; break;
        case regs::PRAMDAC_FP_HVALID_START: value = fp.hvalid_start; break;
        case regs::PRAMDAC_FP_HVALID_END: value = fp.hvalid_end; break;
        case regs::PRAMDAC_UNDOCUMENTED_6A0: value = 0; break;
        default: value = 0; break;
    }
    value >>= (offset & 3) * 8;
    if (width < 4) value &= (1u << (width * 8)) - 1;
    return true;
}

bool core::pramdac_write(u32 offset, u8 width, u32 value) {
    if ((width != 1 && width != 2 && width != 4) || (offset & 3) + width > 4) return false;
    const u32 base = offset & ~3u, shift = (offset & 3) * 8;
    u32 old = 0;
    if (width < 4 && !pramdac_read(base, 4, old)) return false;
    const u32 mask = width == 4 ? 0xffffffffu : ((1u << (width * 8)) - 1) << shift;
    const u32 next = (old & ~mask) | ((value << shift) & mask);
    switch (base) {
        case regs::PRAMDAC_VPLL_COEFF:
            if (next & ~regs::nvpll_fields) return false;
            vpll.coefficient = next;
            return true;
        case regs::PRAMDAC_MPLL_COEFF:
            if (next & ~regs::nvpll_fields) return false;
            mpll.coefficient = next;
            mpll.written = true;
            return true;
        case regs::PRAMDAC_NVPLL_COEFF:
            if (next & ~regs::nvpll_fields) return false;
            nvpll.coefficient = next;
            nvpll.coefficient_written = true;
            nvpll.hz = pll_frequency(model, next);
            return true;
        case regs::PRAMDAC_PLL_COEFF_SELECT:
            if (next & ~model.pll_select_mask) return false;
            nvpll.select = next;
            nvpll.select_written = true;
            return true;
        case regs::PRAMDAC_PLL_TEST_COUNTER: return true;
        case regs::PRAMDAC_GENERAL_CONTROL: general_control = next; return true;
        case regs::PRAMDAC_CURSOR_POSITION: cursor_position = next; return true;
        case regs::PRAMDAC_FP_VDISPLAY_END: fp.vdisplay_end = next; return true;
        case regs::PRAMDAC_FP_VTOTAL: fp.vtotal = next; return true;
        case regs::PRAMDAC_FP_VCRTC: fp.vcrtc = next; return true;
        case regs::PRAMDAC_FP_VSYNC_START: fp.vsync_start = next; return true;
        case regs::PRAMDAC_FP_VSYNC_END: fp.vsync_end = next; return true;
        case regs::PRAMDAC_FP_VVALID_START: fp.vvalid_start = next; return true;
        case regs::PRAMDAC_FP_VVALID_END: fp.vvalid_end = next; return true;
        case regs::PRAMDAC_FP_HDISPLAY_END: fp.hdisplay_end = next; return true;
        case regs::PRAMDAC_FP_HTOTAL: fp.htotal = next; return true;
        case regs::PRAMDAC_FP_HCRTC: fp.hcrtc = next; return true;
        case regs::PRAMDAC_FP_HSYNC_START: fp.hsync_start = next; return true;
        case regs::PRAMDAC_FP_HSYNC_END: fp.hsync_end = next; return true;
        case regs::PRAMDAC_FP_HVALID_START: fp.hvalid_start = next; return true;
        case regs::PRAMDAC_FP_HVALID_END: fp.hvalid_end = next; return true;
        default: return true;
    }
}

u64 core::core_clock_hz() const {
    if (!nvpll.coefficient_written || !nvpll.select_written || !(nvpll.select & regs::core_programmable)) return 0;
    return nvpll.hz;
}

u64 core::memory_clock_hz() const {
    if (!mpll.written || !nvpll.select_written || !(nvpll.select & regs::memory_programmable)) return 0;
    return pll_frequency(model, mpll.coefficient);
}
}
