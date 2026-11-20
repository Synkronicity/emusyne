#include "../nvxx.h"
#include "../regs.h"
#include <array>
#include <cstring>

namespace NVxx {
namespace {
u64 pll_frequency(const chip &model, u32 coefficient) {
    const u32 m = coefficient & 255, n = (coefficient >> 8) & 255, p = (coefficient >> 16) & 7;
    if (!m || !n) return 0;
    return model.crystal_numerator * n / (model.crystal_denominator * m * (1u << p));
}

// Standard VGA write masks for the indexed register files.
constexpr std::array<u8, 8> vga_seq_mask{0x03, 0x3d, 0x0f, 0x3f, 0x0e, 0x00, 0x00, 0xff};
constexpr std::array<u8, 16> vga_gfx_mask{0x0f, 0x0f, 0x0f, 0x1f, 0x03, 0x7b, 0x0f, 0x0f, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
}

bool core::pramdac_read(u32 offset, u8 width, u32 &value) const {
    if ((width != 1 && width != 2 && width != 4) || (offset & 3) + width > 4) return false;
    switch (offset & ~3u) {
        case regs::PRAMDAC_MPLL_COEFF: value = mpll.coefficient; break;
        case regs::PRAMDAC_VPLL_COEFF: value = vpll.coefficient; break;
        case regs::PRAMDAC_NVPLL_COEFF:
            if (!nvpll.coefficient_written) return false;
            value = nvpll.coefficient; break;
        case regs::PRAMDAC_PLL_COEFF_SELECT:
            if (!nvpll.select_written) return false;
            value = nvpll.select; break;
        case regs::PRAMDAC_PLL_TEST_COUNTER:
            // immediately-locked PLLs, including VPLL2
            value = 0xf8000000u; break;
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
            vpll.coefficient = next; return true;
        case regs::PRAMDAC_MPLL_COEFF:
            if (next & ~regs::nvpll_fields) return false;
            mpll.coefficient = next; mpll.written = true; return true;
        case regs::PRAMDAC_NVPLL_COEFF:
            if (next & ~regs::nvpll_fields) return false;
            nvpll.coefficient = next; nvpll.coefficient_written = true; return true;
        case regs::PRAMDAC_PLL_COEFF_SELECT:
            if (next & ~model.pll_select_mask) return false;
            nvpll.select = next; nvpll.select_written = true; return true;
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
    if (!nvpll.coefficient_written || !nvpll.select_written ||
        !(nvpll.select & regs::core_programmable)) return 0;
    return pll_frequency(model, nvpll.coefficient);
}

u64 core::memory_clock_hz() const {
    if (!mpll.written || !nvpll.select_written || !(nvpll.select & regs::memory_programmable)) return 0;
    return pll_frequency(model, mpll.coefficient);
}

bool core::prmvio_read(u32 offset, u8 width, u32 &value) {
    if (width != 1) return false;
    switch (offset & 0x3ff) {
        case 0x3c3: value = video_subsystem; return true;
        case 0x3cc: value = misc_output; return true;
        case 0x3c1: value = vga.attr_index < 0x15 ? vga.attr[vga.attr_index & 0x1f] : 0; return true;
        case 0x3c4: value = vga.seq_index; return true;
        case 0x3c5: value = vga.seq[vga.seq_index]; return true;
        case 0x3c6: value = vga.pel_mask; return true;
        case 0x3c7: value = vga.dac_state; return true;
        case 0x3c8: value = vga.dac_write_index; return true;
        case 0x3c9:
            value = vga.palette[static_cast<u32>(vga.dac_read_index) * 3 + vga.dac_sub_index];
            if (++vga.dac_sub_index == 3) { vga.dac_sub_index = 0; ++vga.dac_read_index; }
            return true;
        case 0x3ca: value = vga.feature_control; return true;
        case 0x3ba: case 0x3da:
            // The read resets the attribute flip-flop.
            value = (vga.seq[1] & 0x20) ? 0 : 1;
            if (vga.retrace_flip) value |= 8;
            vga.retrace_flip ^= 1; vga.attr_flip_flop = 0; return true;
        case 0x3ce: value = vga.gfx_index; return true;
        case 0x3cf: value = vga.gfx[vga.gfx_index]; return true;
        default: return false;
    }
}

bool core::prmvio_write(u32 offset, u8 width, u32 value) {
    if (width != 1) return false;
    switch (offset & 0x3ff) {
        case 0x3c3:
            if (value & ~1u) return false;
            video_subsystem = static_cast<u8>(value); return true;
        case 0x3c2:
            misc_output = static_cast<u8>(value & ~0x10u); return true;
        case 0x3c0:
            if (!vga.attr_flip_flop) {
                vga.attr_index = static_cast<u8>(value & 0x3f);
            } else switch (vga.attr_index & 0x1f) {
                case 0x00 ... 0x0f: vga.attr[vga.attr_index & 0x1f] = static_cast<u8>(value & 0x3f); break;
                case 0x10: vga.attr[0x10] = static_cast<u8>(value & ~0x10u); break;
                case 0x11: vga.attr[0x11] = static_cast<u8>(value); break;
                case 0x12: vga.attr[0x12] = static_cast<u8>(value & ~0xc0u); break;
                case 0x13: vga.attr[0x13] = static_cast<u8>(value & ~0xf0u); break;
                case 0x14: vga.attr[0x14] = static_cast<u8>(value & ~0xf0u); break;
                default: break;
            }
            vga.attr_flip_flop ^= 1; return true;
        case 0x3c4: vga.seq_index = static_cast<u8>(value & 7); return true;
        case 0x3c5: vga.seq[vga.seq_index] = static_cast<u8>(value & vga_seq_mask[vga.seq_index]); return true;
        case 0x3c6: vga.pel_mask = static_cast<u8>(value); return true;
        case 0x3c7: vga.dac_read_index = static_cast<u8>(value); vga.dac_sub_index = 0; vga.dac_state = 3; return true;
        case 0x3c8: vga.dac_write_index = static_cast<u8>(value); vga.dac_sub_index = 0; vga.dac_state = 0; return true;
        case 0x3c9:
            vga.dac_cache[vga.dac_sub_index] = static_cast<u8>(value);
            if (++vga.dac_sub_index == 3) {
                std::memcpy(&vga.palette[static_cast<u32>(vga.dac_write_index) * 3], vga.dac_cache.data(), 3);
                vga.palette_written = true;
                vga.dac_sub_index = 0; ++vga.dac_write_index;
            }
            return true;
        case 0x3ca: vga.feature_control = static_cast<u8>(value & 0x10u); return true;
        case 0x3ce: vga.gfx_index = static_cast<u8>(value & 0xf); return true;
        case 0x3cf: vga.gfx[vga.gfx_index] = static_cast<u8>(value & vga_gfx_mask[vga.gfx_index]); return true;
        default: return false;
    }
}

bool core::display_ramp(std::array<u8, 768> &ramp) const {
    if (!vga.palette_written) return false;
    const bool dac8 = (general_control >> 20) & 1;
    bool linear = true;
    for (u32 i = 0; i < 768; ++i) {
        const u8 entry = vga.palette[i];
        ramp[i] = dac8 ? entry : static_cast<u8>(entry << 2 | entry >> 4);
        linear &= entry == (dac8 ? i / 3 : i / 3 >> 2);
    }
    return !linear;
}
}
