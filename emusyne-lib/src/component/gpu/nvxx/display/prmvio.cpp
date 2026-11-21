#include "../nvxx.h"
#include <array>
#include <cstring>

namespace NVxx {
namespace {
// Standard VGA write masks for the indexed register files.
constexpr std::array<u8, 8> vga_seq_mask{0x03, 0x3d, 0x0f, 0x3f, 0x0e, 0x00, 0x00, 0xff};
constexpr std::array<u8, 16> vga_gfx_mask{0x0f, 0x0f, 0x0f, 0x1f, 0x03, 0x7b, 0x0f, 0x0f, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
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
            if (++vga.dac_sub_index == 3) {
                vga.dac_sub_index = 0;
                ++vga.dac_read_index;
            }
            return true;
        case 0x3ca: value = vga.feature_control; return true;
        case 0x3ba: case 0x3da:
            // The read resets the attribute flip-flop.
            value = (vga.seq[1] & 0x20) ? 0 : 1;
            if (vga.retrace_flip) value |= 8;
            vga.retrace_flip ^= 1;
            vga.attr_flip_flop = 0;
            return true;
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
            video_subsystem = static_cast<u8>(value);
            return true;
        case 0x3c2:
            misc_output = static_cast<u8>(value & ~0x10u);
            return true;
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
            vga.attr_flip_flop ^= 1;
            return true;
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
                vga.dac_sub_index = 0;
                ++vga.dac_write_index;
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
