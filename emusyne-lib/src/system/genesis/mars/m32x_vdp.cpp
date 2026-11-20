#include "m32x_vdp.h"
#include "helpers/multisize_memaccess.h"
#include "../genesis_bus.h"

namespace genesis {

void M32X_VDP::reset()
{
    bitmap_mode.u = 0;
    bitmap_mode.pal = 1;
    screen_shift = 0;
    autofill_len = autofill_addr = autofill_data = 0;
    frame_ctrl = 0;
    fb_display = 0;
    fs_pending = 0;
    for (auto &c : cram) c = 0;
}

u16 M32X_VDP::reg_read(u32 offset, u16 old, bool ext_busy) const
{
    switch (offset) {
        case 0x00: return bitmap_mode.u;
        case 0x02: return screen_shift;
        case 0x04: return autofill_len;
        case 0x06: return autofill_addr;
        case 0x08: return autofill_data;
        case 0x0A: {
            bool vblk = (frame_ctrl & 0x8000) != 0;
            bool hblk = md_vdp && md_vdp->hblank_now();
            bool pal_busy = !vblk && !hblk && (bitmap_mode.u & 1);
            bool fb_busy = (cur_mode() != 0 && fs_pending != fb_display)
                         || ext_busy;
            return (vblk ? 0x8000 : 0)
                 | (hblk ? 0x4000 : 0)
                 | (pal_busy ? 0 : 0x2000)
                 | (fb_busy ? 0x0002 : 0)
                 | fb_display;
        }
        default: break;
    }
    return old;
}

bool M32X_VDP::reg_write(u32 offset, u16 val, u16 mask)
{
    switch (offset) {
        case 0x00: {
            u16 nv = (bitmap_mode.u & ~mask) | (val & mask);
            bitmap_mode.u = (bitmap_mode.u & 0x8000) | (nv & 0x00C3);
            return false;
        }
        case 0x02: screen_shift = ((screen_shift & ~mask) | (val & mask)) & 0x1; return false;
        case 0x04: autofill_len = ((autofill_len & ~mask) | (val & mask)) & 0xFF; return false;
        case 0x06: autofill_addr = (autofill_addr & ~mask) | (val & mask); return false;
        case 0x08: autofill_data = (autofill_data & ~mask) | (val & mask); return true;
        case 0x0A: {
            fs_pending = (((frame_ctrl & ~mask) | (val & mask)) & 0x1);
            if ((frame_ctrl & 0x8000) || cur_mode() == 0)
                fb_display = fs_pending;
            return false;
        }
        default: return false;
    }
}


u32 M32X_VDP::autofill(u8 *back)
{
    u32 len = (autofill_len & 0xFF) + 1;
    u32 base = autofill_addr & 0xFF00;
    u32 lo = autofill_addr & 0x00FF;
    for (u32 i = 0; i < len; i++) {
        u32 word_addr = base | ((lo + i) & 0xFF);
        cWT_be<2>(back, (word_addr << 1) & 0x1FFFF, autofill_data);
    }
    autofill_addr = static_cast<u16>(base | ((lo + len) & 0xFF));
    return len;
}

void M32X_VDP::composite_line(const u8 *dfb, u16 *md_line, u32 line, bool h40) const
{
    const u32 mode = cur_mode();
    if (mode == 0) return;

    const u32 hoff = h40 ? 0 : 13;

    auto read_w = [&](u32 byteoff) -> u16 {
        byteoff &= 0x1FFFF;
        return static_cast<u16>((dfb[byteoff] << 8) | dfb[byteoff + 1]);
    };

    u32 data_byte = static_cast<u32>(read_w((line & 0xFF) * 2)) << 1;

    const u32 pri = bitmap_mode.pri;
    const u32 sft = screen_shift & 1;

    u32 rl_remaining = 0, rl_ptr = data_byte;
    u8 rl_index = 0;

    for (u32 px = 0; px < 320; px++) {
        u16 color15 = 0;
        u32 through = 0;

        switch (mode) {
            case 1: {
                u32 eff = px + sft;
                u16 w = read_w(data_byte + ((eff >> 1) << 1));
                u8 idx = (eff & 1) ? static_cast<u8>(w & 0xFF) : static_cast<u8>(w >> 8);
                u16 c = cram[idx];
                through = c >> 15; color15 = c & 0x7FFF;
                break;
            }
            case 2: {
                u16 w = read_w(data_byte + (px << 1));
                through = w >> 15; color15 = w & 0x7FFF;
                break;
            }
            default: {
                while (rl_remaining == 0) {
                    u16 w = read_w(rl_ptr); rl_ptr += 2;
                    rl_remaining = ((w >> 8) & 0xFF) + 1;
                    rl_index = static_cast<u8>(w & 0xFF);
                }
                rl_remaining--;
                u16 c = cram[rl_index];
                through = c >> 15; color15 = c & 0x7FFF;
                break;
            }
        }

        const u32 di = hoff + px * 4;
        if (di + 3 >= 1280) break;
        u16 *dst = &md_line[di];
        bool md_transparent = ((dst[0] >> 12) & 7) == 3;
        if (!md_transparent && !(through ^ pri)) continue;

        u16 out = static_cast<u16>(0x8000 | color15);
        dst[0] = out; dst[1] = out; dst[2] = out; dst[3] = out;
    }
}

} // namespace genesis
