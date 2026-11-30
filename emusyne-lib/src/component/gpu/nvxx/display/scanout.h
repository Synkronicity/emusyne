#pragma once
#include "helpers/int.h"

namespace NVxx {
// CR28 bits 1:0 select 8/16/32 bpp. The start adds CR19 bits 4:0 above CR0C/0D in 4-byte units
// to PCRTC START; the pitch adds CR19 bits 7:5 and CR42 bit 6 above CR13 in 8-byte units. Width
// and height take their overflow bits from CR2D, CR25 and CR41; CR09 bit 7 scan-doubles. PRAMDAC
// GENERAL_CONTROL's ALT_MODE_SEL picks 5-6-5 for 16 bpp, and BPC_8BITS widens the palette DAC to
// 8 bits.
// tv_fields, the Xbox's: its TV encoder takes every other CRTC line a field in an interlaced mode.
// Direct3D's field rendering programs the CRTC pitch as half its buffers' rows, a line exactly two
// pitches wide, so each field's lines are whole rows of one buffer, and moves START back half a row
// for the field that begins a line down. The picture is the field shown: the one whose first line
// begins a buffer (a page), its lines at twice the pitch.
struct scanout_geometry {
    u32 start{}, pitch{}, width{}, height{}, bpp{};
    bool rgb565{}, dac8{};
};
template<class Registers>
scanout_geometry crtc_scanout(const Registers &cr, u32 pcrtc_start, u32 general_control, bool tv_fields = false) {
    scanout_geometry s;
    const u32 depth = cr(0x28) & 3;
    s.bpp = depth == 1 ? 8 : depth == 2 ? 16 : 32;
    s.start = ((u32(cr(0x0d)) | (u32(cr(0x0c)) << 8) | (u32(cr(0x19) & 0x1f) << 16)) << 2) + pcrtc_start;
    s.pitch = (u32(cr(0x13)) | (u32(cr(0x19) >> 5) << 8) | (u32((cr(0x42) >> 6) & 1) << 11)) << 3;
    s.width = (u32(cr(0x01)) + (u32(cr(0x2d) & 0x02) << 7) + 1) * 8;
    s.height = (u32(cr(0x12)) | (u32(cr(0x07) & 0x02) << 7) | (u32(cr(0x07) & 0x40) << 3) |
                (u32(cr(0x25) & 0x02) << 9) | (u32(cr(0x41) & 0x04) << 9)) + 1;
    if (cr(0x09) & 0x80) s.height = (s.height + 1) / 2;
    if (tv_fields && s.pitch && s.width * (s.bpp / 8) == 2 * s.pitch) {
        if ((s.start & 0xfff) && !((s.start + s.pitch) & 0xfff)) s.start += s.pitch;
        s.pitch *= 2;
        s.height /= 2;
    }
    // A line wider than the buffer's rows: the picture is the rows' width, the TV encoder's active
    // window narrower than the CRTC's line.
    if (const u32 bytes = s.bpp / 8; s.pitch && s.width * bytes > s.pitch) s.width = s.pitch / bytes;
    s.rgb565 = (general_control >> 12) & 1;
    s.dac8 = (general_control >> 20) & 1;
    return s;
}
}
