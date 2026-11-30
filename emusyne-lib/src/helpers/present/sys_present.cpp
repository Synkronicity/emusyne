//
// Created on 1/24/2024.
//
#include <cassert>
#include <cstring>
#include <cstdio>
#include <algorithm>

#include "sys_present.h"
#include "emusyne_build_config.h"
#include "helpers/color.h"
#include "helpers/debugger/debugger.h"
#include "system/commodore64/c64_vic2_color.h"
#include "system/ngp/kxge.h"
#include "component/gpu/huc6260/huc6260.h"
#include "system/ps1/ps1_display_values.h"

static u32 calc_stride(u32 out_width, u32 in_width)
{
    return (out_width - in_width);
}

static u32 *calc_start_pos(void *buf, u32 x_off, u32 y_off, u32 width)
{
    u32 *a = (u32 *)buf;
    return a + (y_off * width) + x_off;
}

static u32 to_RGBA(u32 val)
{
    // At some point in the past, for SDL2 on Mac, we had BGRA palettes.
    // This will convert to RGBA for WebGPU.
    u8 *v = (u8 *)&val;
    return (v[3] << 24) | (v[0] << 16) | (v[1] << 8) | (v[2]);
}

static constexpr u32 make_rgba(u32 r, u32 g, u32 b)
{
    return 0xFF000000u | (b << 16) | (g << 8) | r;
}

static u32 present_buffer_for_pixel(const jsm_present_context *ctx, u32 y, u32 x, u32 default_buffer)
{
    if (!ctx || !ctx->partial) return default_buffer & 1;
    if (y < ctx->split_y) return ctx->draw_buffer & 1;
    if (y > ctx->split_y) return ctx->complete_buffer & 1;
    if (ctx->split_x >= 0 && x < static_cast<u32>(ctx->split_x)) return ctx->draw_buffer & 1;
    return ctx->complete_buffer & 1;
}

template<typename T>
static T *present_buffer(physical_io_device &device, const jsm_present_context *ctx, u32 y, u32 x, u32 default_buffer)
{
    return static_cast<T *>(device.display.output[present_buffer_for_pixel(ctx, y, x, default_buffer)]);
}

template<typename T>
static T *present_metadata_buffer(physical_io_device &device, const jsm_present_context *ctx, u32 y, u32 x, u32 default_buffer)
{
    return static_cast<T *>(device.display.output_debug_metadata[present_buffer_for_pixel(ctx, y, x, default_buffer)]);
}

static const u32 TIA_palette[128] = {
        0xff000000, 0xff444400, 0xff702800, 0xff841800,
        0xff880000, 0xff78005c, 0xff480078, 0xff140084,
        0xff000088, 0xff00187c, 0xff002c5c, 0xff00402c,
        0xff003c00, 0xff143800, 0xff2c3000, 0xff442800,
        0xff404040, 0xff646410, 0xff844414, 0xff983418,
        0xff9c2020, 0xff8c2074, 0xff602090, 0xff302098,
        0xff1c209c, 0xff1c3890, 0xff1c4c78, 0xff1c5c48,
        0xff205c20, 0xff345c1c, 0xff4c501c, 0xff644818,
        0xff6c6c6c, 0xff848424, 0xff985c28, 0xffac5030,
        0xffb03c3c, 0xffa03c88, 0xff783ca4, 0xff4c3cac,
        0xff3840b0, 0xff3854a8, 0xff386890, 0xff387c64,
        0xff407c40, 0xff507c38, 0xff687034, 0xff846830,
        0xff909090, 0xffa0a034, 0xffac783c, 0xffc06848,
        0xffc05858, 0xffb0589c, 0xff8c58b8, 0xff6858c0,
        0xff505cc0, 0xff5070bc, 0xff5084ac, 0xff509c80,
        0xff5c9c5c, 0xff6c9850, 0xff848c4c, 0xffa08444,
        0xffb0b0b0, 0xffb8b840, 0xffbc8c4c, 0xffd0805c,
        0xffd07070, 0xffc070b0, 0xffa070cc, 0xff7c70d0,
        0xff6874d0, 0xff6888cc, 0xff689cc0, 0xff68b494,
        0xff74b474, 0xff84b468, 0xff9ca864, 0xffb89c58,
        0xffc8c8c8, 0xffd0d050, 0xffcca05c, 0xffe09470,
        0xffe08888, 0xffd084c0, 0xffb484dc, 0xff9488e0,
        0xff7c8ce0, 0xff7c9cdc, 0xff7cb4d4, 0xff7cd0ac,
        0xff8cd08c, 0xff9ccc7c, 0xffb4c078, 0xffd0b46c,
        0xffdcdcdc, 0xffe8e85c, 0xffdcb468, 0xffeca880,
        0xffeca0a0, 0xffdc9cd0, 0xffc49cec, 0xffa8a0ec,
        0xff90a4ec, 0xff90b4ec, 0xff90cce8, 0xff90e4c0,
        0xffa4e4a4, 0xffb4e490, 0xffccd488, 0xffe8cc7c,
        0xffececec, 0xfffcfc68, 0xfffcbc94, 0xfffcb4b4,
        0xffecb0e0, 0xffd4b0fc, 0xffbcb4fc, 0xffa4b8fc,
        0xffa4c8fc, 0xffa4e0fc, 0xffa4fcd4, 0xffb8fcb8,
        0xffc8fca4, 0xffe0ec9c, 0xfffce08c, 0xffffffff
};

static const u32 PAL_TIA_palette[128] = {
        0xff0b0b0b, 0xff0b0b0b, 0xff3b2400, 0xff004500,
        0xff590000, 0xff004900, 0xff640012, 0xff003d29,
        0xff550046, 0xff003651, 0xff4c007c, 0xff002d83,
        0xff220096, 0xff00009a, 0xff0b0b0b, 0xff0b0b0b,
        0xff333333, 0xff333333, 0xff664700, 0xff006f00,
        0xff802700, 0xff007200, 0xff890821, 0xff006a48,
        0xff88006e, 0xff005a7d, 0xff75009d, 0xff003ea4,
        0xff5200b6, 0xff241db6, 0xff333333, 0xff333333,
        0xff595959, 0xff595959, 0xff8b7000, 0xff3b9200,
        0xffa15700, 0xff169216, 0xffa73d4d, 0xff048e63,
        0xffa5318d, 0xff117e9c, 0xff932eb8, 0xff2d65bf,
        0xff7538cf, 0xff504ad0, 0xff595959, 0xff595959,
        0xff7b7b7b, 0xff7b7b7b, 0xffac9200, 0xff65b009,
        0xffbc7937, 0xff45af45, 0xffc26472, 0xff3caa84,
        0xffc159aa, 0xff429cb8, 0xffaf57d2, 0xff5685da,
        0xff945fe8, 0xff746fe9, 0xff7b7b7b, 0xff7b7b7b,
        0xff999999, 0xff999999, 0xffc5ae36, 0xff85ca3d,
        0xffd6985f, 0xff6bc96b, 0xffdc8491, 0xff62c5a2,
        0xffda7cc5, 0xff68b7d2, 0xffca7aeb, 0xff79a2f2,
        0xffb181ff, 0xff928eff, 0xff999999, 0xff999999,
        0xffb6b6b6, 0xffb6b6b6, 0xffdec85e, 0xffa3e364,
        0xffeeb381, 0xff8be38b, 0xfff4a3ae, 0xff83dfbe,
        0xfff39adf, 0xff88d2eb, 0xffe499ff, 0xff99bfff,
        0xffc5a0ff, 0xffb1adff, 0xffb6b6b6, 0xffb6b6b6,
        0xffcfcfcf, 0xffcfcfcf, 0xfff7e27f, 0xffbffc84,
        0xffffce9e, 0xffa9fba9, 0xffffbeca, 0xffa1f8d9,
        0xffffb9f3, 0xffa6ebff, 0xffecb7ff, 0xffb7dbff,
        0xffd6bdff, 0xffcecaff, 0xffcfcfcf, 0xffcfcfcf,
        0xffe6e6e6, 0xffe6e6e6, 0xfffff19e, 0xffd5ffa5,
        0xffffdcbd, 0xffc5ffc5, 0xffffdae0, 0xffbeffe9,
        0xffffd4f6, 0xffc3ffff, 0xfff3d4ff, 0xffd3f5ff,
        0xffe8daff, 0xffe9e5ff, 0xffe6e6e6, 0xffe6e6e6
};

static const u32 ZXS_palette[2][8] = {
        {0xFF000000, 0xFF0000D8, 0xFFD80000,
         0xFFD800D8, 0xFF00D800, 0xFF00D8D8,
         0xFFD8D800, 0xFFD8D8D8},
         {0xFF000000, 0xFF0000FF, 0xFFFF0000,
          0xFFFF00FF, 0xFF00FF00, 0xFF00FFFF,
          0xFFFFFF00, 0xFFFFFFFF}
};

static const u32 pc_vga_pal16[16] = {
    0xFF000000, 0xFFAA0000, 0xFF00AA00, 0xFFAAAA00, 0xFF0000AA, 0xFFAA00AA, 0xFF0055AA, 0xFFAAAAAA,
    0xFF555555, 0xFFFF5555, 0xFF55FF55, 0xFFFFFF55, 0xFF5555FF, 0xFFFF55FF, 0xFF55FFFF, 0xFFFFFFFF,
};

void pc386_present(physical_io_device &device, void *out_buf, u32 out_width, u32 out_height, const jsm_present_context *ctx)
{
    u32 *imgdata = static_cast<u32 *>(out_buf);
    const u32 default_buffer = device.display.active_draw_buffer ^ 1;
    const u32 *meta = static_cast<const u32 *>(device.display.output_debug_metadata[default_buffer]);
    bool gfx = meta && meta[0] == 1;
    const u32 width = std::min(device.display.pixelometry.cols.visible, out_width);
    const u32 height = std::min(device.display.pixelometry.rows.visible, out_height);
    const u32 source_stride = device.display.pixelometry.cols.max_visible;
    const u32 bpp = device.display.cur_output_bpp ? device.display.cur_output_bpp : 8;
    const u32 bytes = (bpp + 7) >> 3;
    const u32 row_bytes = source_stride * bytes;
    for (u32 y = 0; y < height; y++) {
        for (u32 x = 0; x < width; x++) {
            const u8 *output = present_buffer<u8>(device, ctx, y, x, default_buffer);
            const u8 *px = output + (y * row_bytes) + x * bytes;
            u32 rgba;
            switch (bpp) {
                case 15: { // RGB555 little-endian
                    const u16 v = static_cast<u16>(px[0] | (px[1] << 8));
                    const u32 r = (v >> 10) & 31, g = (v >> 5) & 31, b = v & 31;
                    rgba = make_rgba(r * 255 / 31, g * 255 / 31, b * 255 / 31);
                    break;
                }
                case 16: { // RGB565 little-endian
                    const u16 v = static_cast<u16>(px[0] | (px[1] << 8));
                    const u32 r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
                    rgba = make_rgba(r * 255 / 31, g * 255 / 63, b * 255 / 31);
                    break;
                }
                case 24: rgba = make_rgba(px[2], px[1], px[0]); break; // packed B,G,R
                case 32: rgba = make_rgba(px[2], px[1], px[0]); break; // B,G,R,unused
                default: rgba = gfx ? meta[1 + px[0]] : pc_vga_pal16[px[0] & 15]; break;
            }
            imgdata[(y * out_width) + x] = rgba;
        }
    }
}

void mac512k_present(physical_io_device &device, void *out_buf, u32 out_width, u32 out_height, const jsm_present_context *ctx)
{
    u32* imgdata = (u32 *)out_buf;
    const u32 default_buffer = device.display.active_draw_buffer ^ 1;
    for (u32 ry = 0; ry < 342; ry++) {
        u32 y = ry;
        for (u32 rx = 0; rx < 512; rx++) {
            u32 x = rx;
            u32 di = ((y * out_width) + x);
            u32 ulai = (y * 512) + x;

            u8* output = present_buffer<u8>(device, ctx, y, x, default_buffer);
            u32 color = output[ulai];

            imgdata[di] = color ? 0xFF000000 : 0xFFFFFFFF;
        }
    }
}

// Quadra DAFB: 1bpp is Mac B&W, bit set = black; 2/4/8bpp index the CLUT; 16bpp is big-endian RGB555.
void quadra_present(physical_io_device &device, void *out_buf, u32 out_width, u32 out_height, const jsm_present_context *ctx)
{
    u32 *img = static_cast<u32 *>(out_buf);
    JSM_DISPLAY &d = device.display;
    const u32 buf = d.active_draw_buffer ^ 1;
    const u8 *fb = static_cast<const u8 *>(d.output[buf]);
    if (!fb) return;
    const u32 w = d.cur_output_width, h = d.cur_output_height;
    const u32 bpp = d.cur_output_bpp ? d.cur_output_bpp : 1;
    const u32 rowbytes = (w * bpp + 7) >> 3;
    for (u32 y = 0; y < h && y < out_height; y++) {
        const u8 *row = fb + static_cast<size_t>(y) * rowbytes;
        u32 *orow = img + static_cast<size_t>(y) * out_width;
        for (u32 x = 0; x < w && x < out_width; x++) {
            u32 rgba;
            switch (bpp) {
                case 1: rgba = ((row[x >> 3] >> (7 - (x & 7))) & 1) ? 0xFF000000u : 0xFFFFFFFFu; break;
                case 2: rgba = d.clut[(row[x >> 2] >> (6 - 2 * (x & 3))) & 3]; break;
                case 4: rgba = d.clut[(row[x >> 1] >> (4 - 4 * (x & 1))) & 0xF]; break;
                case 8: rgba = d.clut[row[x]]; break;
                case 16: { const u16 p = static_cast<u16>((row[x * 2] << 8) | row[x * 2 + 1]);
                           const u32 r = (p >> 10) & 31, g = (p >> 5) & 31, b = p & 31;
                           rgba = make_rgba(r * 255 / 31, g * 255 / 31, b * 255 / 31); break; }
                default: rgba = 0xFF000000u; break;
            }
            orow[x] = rgba;
        }
    }
}

void apple2_present(physical_io_device &device, void *out_buf, u32 x_offset, u32 y_offset, u32 out_width, u32 out_height, const jsm_present_context *ctx)
{
    u32* img32 = calc_start_pos(out_buf, x_offset, y_offset, out_width);
    u32 stride = calc_stride(out_width, 560);
    const u32 default_buffer = device.display.active_draw_buffer ^ 1;

    u32 color_mode = ctx ? ctx->apple2_color_mode : 0;
    bool respect_burst = ctx ? ctx->apple2_respect_burst : true;

    static constexpr u32 ntsc_colors4[4] = {
        make_rgba(0xBF, 0x3F, 0xBF),
        make_rgba(0x00, 0x40, 0xE0),
        make_rgba(0x00, 0xC0, 0x00),
        make_rgba(0xE0, 0x60, 0x00),
    };

    for (u32 y = 0; y < 192; y++) {
        u8 *appleo = present_buffer<u8>(device, ctx, y, 0, default_buffer);
        u8 *line = appleo + (y * 560);
        bool text_row = (line[0] & 0x80u) != 0;
        bool force_mono = (color_mode == 0) || (text_row && respect_burst && color_mode == 2);

        for (u32 lx = 0; lx < 280; lx++) {
            u32 x = lx << 1;
            u8 pval = line[x] & 0x7F;
            bool pixel_on = pval & 1u;
            bool left_on = (lx > 0) && (line[x - 2] & 1u);
            bool right_on = (lx < 279) && (line[x + 2] & 1u);
            u32 color;

            if (force_mono) {
                color = pixel_on ? 0xFFFFFFFFu : 0xFF000000u;
            } else if (color_mode == 1) {
                color = pixel_on ? 0xFF33FF33u : 0xFF000000u;
            } else if (pixel_on) {
                u8 pal = (pval >> 1) & 1u;
                u32 phase = ((lx & 1u) * 2u + pal) & 3u;
                color = (left_on || right_on) ? 0xFFFFFFFFu : ntsc_colors4[phase];
            } else if (left_on && right_on) {
                u8 pal = (line[x - 2] >> 1) & 1u;
                u32 phase = ((((lx - 1) & 1u) * 2u) + pal) & 3u;
                color = ntsc_colors4[phase];
            } else {
                color = 0xFF000000u;
            }

            img32[0] = color;
            img32[1] = color;
            img32 += 2;
        }
        img32 += stride;
    }
}

void galaksija_present(physical_io_device &device, void *out_buf, u32 out_width, u32 out_height, const jsm_present_context *ctx)
{
    const u32 gwidth = 384;
    u32* imgdata = (u32 *)out_buf;
    const u32 default_buffer = device.display.active_draw_buffer ^ 1;
    for (u32 ry = 0; ry < 320; ry++) {
        u32 y = ry;
        for (u32 rx = 0; rx < gwidth; rx++) {
            u32 x = rx;
            u32 di = ((y * out_width) + x);
            u32 ulai = (y * gwidth) + x;

            u8* output = present_buffer<u8>(device, ctx, y, x, default_buffer);
            u32 color = output[ulai];
            color = 0xFF000000 | (0xFFFFFF * color);

            /*if ((ry >= 55) && (ry < 264)) {
                if ((rx == 63) || (rx == 320)) color = 0xFFFF0000;
            }
            if ((rx >= 63) && (rx < 320)) {
                if ((ry == 55) || (ry == 264)) color = 0xFFFF0000;
            }*/

            imgdata[di] = color;
        }
    }
}

void cosmac_vip_present(physical_io_device &device, void *out_buf, u32 out_width, u32 out_height, const jsm_present_context *ctx) {

    u32* imgdata = static_cast<u32 *>(out_buf);
    const u32 default_buffer = device.display.active_draw_buffer ^ 1;
    for (u32 ry = 0; ry < 262; ry++) {
        u32 y = ry;
        for (u32 rx = 0; rx < 112; rx++) {
            u32 x = rx;
            u32 di = ((y * out_width) + x);
            u32 ulai = (y * 112) + x;

            u8* output = present_buffer<u8>(device, ctx, y, x, default_buffer);
            u32 color = output[ulai];
            imgdata[di] = color ? 0xFFFFFFFF : 0xFF000000;
        }
    }
}


void zx_spectrum_present(physical_io_device &device, void *out_buf, u32 out_width, u32 out_height, const jsm_present_context *ctx)
{
    u32* imgdata = (u32 *)out_buf;
    const u32 default_buffer = device.display.active_draw_buffer ^ 1;
    for (u32 ry = 0; ry < 304; ry++) {
        u32 y = ry;
        for (u32 rx = 0; rx < 352; rx++) {
            u32 x = rx;
            u32 di = ((y * out_width) + x);
            u32 ulai = (y * 352) + x;

            u8* output = present_buffer<u8>(device, ctx, y, x, default_buffer);
            u32 color = output[ulai];
            u32 pal = (color & 0x08) >> 3;
            color &= 7;

            imgdata[di] = to_RGBA(ZXS_palette[pal][color]);
        }
    }
}

void atari2600_present(physical_io_device &device, void *out_buf, u32 out_width, u32 out_height, bool pal, const jsm_present_context *ctx)
{
    const u32 *pal_tbl = pal ? PAL_TIA_palette : TIA_palette;
    const u32 default_buffer = device.display.active_draw_buffer ^ 1;
    for (u32 y = 0; y < 192; y++) {
        for (u32 x = 0; x < 160; x++) {
            u8* ibuf = present_buffer<u8>(device, ctx, y, x, default_buffer);
            u8* iptr = (u8 *)ibuf + ((y * 160) + x);
            u8* optr = static_cast<u8 *>(out_buf) + (((y * out_width) + x) * 4);

            // TIA colors are CCCC LLL after dropping bit 0, but this table is stored as
            // luminance rows of 16 hues.
            u32 tiacolor = *iptr & 0x7F;
            u32 col = pal_tbl[((tiacolor & 7) << 4) | (tiacolor >> 3)];
            optr[0] = (col >> 16) & 0xFF;
            optr[1] = (col >> 8) & 0xFF;
            optr[2] = col & 0xFF;
            optr[3] = 255;
        }
    }
}

// Translate from DMG output to 32-bit RGBA
void DMG_present(physical_io_device &device, void *out_buf, u32 x_offset, u32 y_offset, u32 out_width, u32 out_height, bool is_event_view_present, const jsm_present_context *ctx)
{
    if (is_event_view_present) memset(out_buf, 0, out_width*out_height*4);
    //u16* ptr = ibuf;

    u32* img32 = calc_start_pos(out_buf, x_offset, y_offset, out_width);
    u32 stride = calc_stride(out_width, 160);
    const u32 default_buffer = device.display.active_draw_buffer ^ 1;

    for (u32 y = 0; y < 144; y++) {
        u8* out_pos_line = ((u8 *)out_buf + (y * out_width * 4));
        for (u32 x = 0; x < 160; x++) {
            u16* ibuf = present_buffer<u16>(device, ctx, y, x, default_buffer);
            u16* mdbuf = present_metadata_buffer<u16>(device, ctx, y, x, default_buffer);
            u16* iptr = (u16 *)((u8 *)ibuf + (((y * 160) + x) * 2));
            u16* mptr = (u16 *)((u8 *)mdbuf + (((y * 160) + x) * 2));
            u8* optr = (u8 *)img32;
            img32++;

            if (is_event_view_present) {
                optr = out_pos_line + (*mptr * 4);
            }

            u32 r, g, b;
            u16 o = *iptr;
            r = o * 85;
            r = 255 - r;
            g = b = r;

            *(optr) = (u8)r;
            *(optr+1) = (u8)g;
            *(optr+2) = (u8)b;
            *(optr+3) = 255;
        }
        img32 += stride;
    }
}

void GBC_present(physical_io_device &device, void *out_buf, u32 x_offset, u32 y_offset, u32 out_width, u32 out_height, bool is_event_view_present, const jsm_present_context *ctx)
{
    if (is_event_view_present) memset(out_buf, 0, out_width*out_height*4);
    //u16* ptr = ibuf;

    u32* img32 = calc_start_pos(out_buf, x_offset, y_offset, out_width);
    u32 stride = calc_stride(out_width, 160);
    const u32 default_buffer = device.display.active_draw_buffer ^ 1;

    for (u32 y = 0; y < 144; y++) {
        u8* out_pos_line = (u8 *)out_buf + (y * out_width * 4);
        for (u32 x = 0; x < 160; x++) {
            u16* ibuf = present_buffer<u16>(device, ctx, y, x, default_buffer);
            u16* mdbuf = present_metadata_buffer<u16>(device, ctx, y, x, default_buffer);
            u16* iptr = ((u16 *)ibuf) + (((y * 160) + x));
            u16* mptr = (u16 *)((u8 *)mdbuf + (((y * 160) + x) * 2));
            u8* optr = (u8 *)img32;
            img32++;

            if (is_event_view_present) {
                optr = out_pos_line + (*mptr * 4);
            }

            u32 r, g, b;
            u16 o = *iptr;
            b = (o & 0x1F);
            g = (o >> 5) & 0x1F;
            r = (o >> 10) & 0x1F;
            r = (r << 3) | (r >> 2);
            g = (g << 3) | (g >> 2);
            b = (b << 3) | (b >> 2);

            *(optr) = (u8)b;
            *(optr+1) = (u8)g;
            *(optr+2) = (u8)r;
            *(optr+3) = 255;
        }
        img32 += stride;
    }
}

static const u32 NES_palette[512] = {
        0xFF525252, 0xFF011A51, 0xFF0F0F65, 0xFF230663, 0xFF36034B, 0xFF400426, 0xFF3F0904, 0xFF321300, 0xFF1F2000, 0xFF0B2A00, 0xFF002F00, 0xFF002E0A, 0xFF00262D, 0xFF000000, 0xFF000000, 0xFF000000,
        0xFFA0A0A0, 0xFF1E4A9D, 0xFF3837BC, 0xFF5828B8, 0xFF752194, 0xFF84235C, 0xFF822E24, 0xFF6F3F00, 0xFF515200, 0xFF316300, 0xFF1A6B05, 0xFF0E692E, 0xFF105C68, 0xFF000000, 0xFF000000, 0xFF000000,
        0xFFFEFFFF, 0xFF699EFC, 0xFF8987FF, 0xFFAE76FF, 0xFFCE6DF1, 0xFFE070B2, 0xFFDE7C70, 0xFFC8913E, 0xFFA6A725, 0xFF81BA28, 0xFF63C446, 0xFF54C17D, 0xFF56B3C0, 0xFF3C3C3C, 0xFF000000, 0xFF000000,
        0xFFFEFFFF, 0xFFBED6FD, 0xFFCCCCFF, 0xFFDDC4FF, 0xFFEAC0F9, 0xFFF2C1DF, 0xFFF1C7C2, 0xFFE8D0AA, 0xFFD9DA9D, 0xFFC9E29E, 0xFFBCE6AE, 0xFFB4E5C7, 0xFFB5DFE4, 0xFFA9A9A9, 0xFF000000, 0xFF000000,
        0xFF4B3432, 0xFF00072E, 0xFF0B0141, 0xFF1D0042, 0xFF300031, 0xFF3B0016, 0xFF3D0300, 0xFF2F0900, 0xFF1C1000, 0xFF091600, 0xFF001800, 0xFF001500, 0xFF000D11, 0xFF000000, 0xFF000000, 0xFF000000,
        0xFF94716C, 0xFF172767, 0xFF301C84, 0xFF4F1385, 0xFF6B116B, 0xFF7C1541, 0xFF7E2116, 0xFF6A2C00, 0xFF4C3800, 0xFF2D4200, 0xFF164500, 0xFF0A4010, 0xFF083239, 0xFF000000, 0xFF000000, 0xFF000000,
        0xFFEEBCB5, 0xFF5D67B0, 0xFF7C59CF, 0xFFA04FD1, 0xFFC04BB4, 0xFFD35184, 0xFFD66051, 0xFFBF6D25, 0xFF9D7B0F, 0xFF79870E, 0xFF5C8A22, 0xFF4B8449, 0xFF49757B, 0xFF362321, 0xFF000000, 0xFF000000,
        0xFFEEBCB5, 0xFFAF98B3, 0xFFBD91C0, 0xFFCD8DC0, 0xFFDB8BB5, 0xFFE38ea1, 0xFFE4948A, 0xFFDA9A75, 0xFFCCA169, 0xFFBCA569, 0xFFAFA774, 0xFFA7A486, 0xFFA69E9D, 0xFF9D7873, 0xFF000000, 0xFF000000,
        0xFF2E4527, 0xFF00132C, 0xFF00073A, 0xFF0A0035, 0xFF150020, 0xFF1F0008, 0xFF210300, 0xFF190D00, 0xFF0C1900, 0xFF012500, 0xFF002C00, 0xFF002800, 0xFF001F13, 0xFF000000, 0xFF000000, 0xFF000000,
        0xFF678B5C, 0xFF083D64, 0xFF182A79, 0xFF2D1A72, 0xFF401251, 0xFF501629, 0xFF522204, 0xFF463400, 0xFF314800, 0xFF1C5900, 0xFF0C6400, 0xFF025E13, 0xFF01503D, 0xFF000000, 0xFF000000, 0xFF000000,
        0xFFAEE19D, 0xFF3C89A6, 0xFF5272BD, 0xFF6C5FB6, 0xFF815492, 0xFF945A64, 0xFF966834, 0xFF897E12, 0xFF719504, 0xFF56A908, 0xFF42B621, 0xFF33AF48, 0xFF319F7A, 0xFF1E3118, 0xFF000000, 0xFF000000,
        0xFFAEE19D, 0xFF7DBBA1, 0xFF86B1AA, 0xFF92A9A7, 0xFF9BA499, 0xFFA3A785, 0xFFA4AD70, 0xFF9EB75F, 0xFF94C156, 0xFF89CA59, 0xFF7FCF66, 0xFF78CC79, 0xFF77C58F, 0xFF6E9362, 0xFF000000, 0xFF000000,
        0xFF2D2E1E, 0xFF000421, 0xFF00002F, 0xFF0A002D, 0xFF15001D, 0xFF1F0006, 0xFF200000, 0xFF180500, 0xFF0B0C00, 0xFF001300, 0xFF001600, 0xFF001300, 0xFF000B0C, 0xFF000000, 0xFF000000, 0xFF000000,
        0xFF66664D, 0xFF072352, 0xFF181767, 0xFF2C0E64, 0xFF3F094C, 0xFF4F0D25, 0xFF511802, 0xFF442400, 0xFF303100, 0xFF1B3C00, 0xFF0B4200, 0xFF013C09, 0xFF002F2F, 0xFF000000, 0xFF000000, 0xFF000000,
        0xFFACAC89, 0xFF3B5F8E, 0xFF5150A5, 0xFF6A44A2, 0xFF803E87, 0xFF93445A, 0xFF95522C, 0xFF86600D, 0xFF6E7001, 0xFF557D02, 0xFF408312, 0xFF317D36, 0xFF2F6E66, 0xFF1D1D11, 0xFF000000, 0xFF000000,
        0xFFACAC89, 0xFF7B8B8B, 0xFF858594, 0xFF907F93, 0xFF9A7D88, 0xFFA17F75, 0xFFA28560, 0xFF9C8C51, 0xFF929348, 0xFF869849, 0xFF7D9B53, 0xFF769865, 0xFF75927A, 0xFF6C6C53, 0xFF000000, 0xFF000000,
        0xFF373759, 0xFF000F53, 0xFF090868, 0xFF170063, 0xFF24004B, 0xFF2A0028, 0xFF260007, 0xFF1A0300, 0xFF090A00, 0xFF001300, 0xFF001A00, 0xFF001B0E, 0xFF001731, 0xFF000000, 0xFF000001, 0xFF000001,
        0xFF7575AB, 0xFF1337A1, 0xFF2C2AC0, 0xFF431BB8, 0xFF571394, 0xFF61125F, 0xFF5B172A, 0xFF482106, 0xFF2C2D00, 0xFF173D00, 0xFF08480D, 0xFF034937, 0xFF06436E, 0xFF000001, 0xFF000001, 0xFF000001,
        0xFFC2C1FF, 0xFF507BFF, 0xFF6E6CFF, 0xFF895AFF, 0xFFA04FF5, 0xFFAB4DBA, 0xFFA5547B, 0xFF8F614A, 0xFF6F6F30, 0xFF558336, 0xFF408E55, 0xFF38908A, 0xFF3D89CA, 0xFF252542, 0xFF000001, 0xFF000001,
        0xFFC2C1FF, 0xFF91A4FF, 0xFF9F9DFF, 0xFFAA95FF, 0xFFB490FF, 0xFFB98FEA, 0xFFB692CF, 0xFFAD98B8, 0xFF9F9FAB, 0xFF93A7AE, 0xFF8AACBD, 0xFF86ADD6, 0xFF88AAF1, 0xFF7D7CB4, 0xFF000001, 0xFF000001,
        0xFF322735, 0xFF00042F, 0xFF050043, 0xFF120041, 0xFF1E0030, 0xFF250017, 0xFF240001, 0xFF180000, 0xFF080600, 0xFF000C00, 0xFF000F00, 0xFF000E00, 0xFF000A12, 0xFF000000, 0xFF000000, 0xFF000000,
        0xFF6D5B73, 0xFF0D2169, 0xFF251686, 0xFF3B0D84, 0xFF4F096A, 0xFF5A0A43, 0xFF58101B, 0xFF451A00, 0xFF2A2600, 0xFF153000, 0xFF063600, 0xFF003414, 0xFF012C3B, 0xFF000000, 0xFF000000, 0xFF000000,
        0xFFB69DBE, 0xFF455AB4, 0xFF634CD4, 0xFF7D40D1, 0xFF943BB5, 0xFFA03C88, 0xFF9F4559, 0xFF89512C, 0xFF695F15, 0xFF506C16, 0xFF3C722B, 0xFF317051, 0xFF33677F, 0xFF211824, 0xFF000000, 0xFF000000,
        0xFFB69DBE, 0xFF8581BA, 0xFF937AC7, 0xFF9E75C6, 0xFFA872BA, 0xFFAD73A8, 0xFFAC7793, 0xFFA37D7E, 0xFF958371, 0xFF8A8872, 0xFF818B7D, 0xFF7C8A8F, 0xFF7C86A3, 0xFF73627A, 0xFF000000, 0xFF000000,
        0xFF242F30, 0xFF000A2F, 0xFF00033D, 0xFF070039, 0xFF120023, 0xFF19000C, 0xFF180000, 0xFF100100, 0xFF050800, 0xFF001100, 0xFF001700, 0xFF001601, 0xFF001117, 0xFF000000, 0xFF000000, 0xFF000000,
        0xFF57686A, 0xFF042D68, 0xFF14207E, 0xFF281277, 0xFF3B0A56, 0xFF450B30, 0xFF44120C, 0xFF371D00, 0xFF232900, 0xFF0F3900, 0xFF024401, 0xFF00421C, 0xFF003943, 0xFF000000, 0xFF000000, 0xFF000000,
        0xFF97AFB2, 0xFF336BB0, 0xFF485CC8, 0xFF614AC0, 0xFF773F9B, 0xFF834170, 0xFF814A43, 0xFF725821, 0xFF5B6711, 0xFF427A16, 0xFF2F8631, 0xFF258457, 0xFF277A86, 0xFF161E20, 0xFF000000, 0xFF000000,
        0xFF97AFB2, 0xFF6B92B1, 0xFF758CBB, 0xFF8083B8, 0xFF897FA9, 0xFF8E7F96, 0xFF8E8382, 0xFF888A72, 0xFF7E9169, 0xFF73996C, 0xFF6A9E7A, 0xFF659D8B, 0xFF6599A0, 0xFF5D6E71, 0xFF000000, 0xFF000000,
        0xFF252525, 0xFF000323, 0xFF000031, 0xFF07002F, 0xFF120020, 0xFF190009, 0xFF180000, 0xFF100000, 0xFF050500, 0xFF000B00, 0xFF000F00, 0xFF000E00, 0xFF00090D, 0xFF000000, 0xFF000000, 0xFF000000,
        0xFF585858, 0xFF051F56, 0xFF14136B, 0xFF280A68, 0xFF3B0650, 0xFF45072B, 0xFF440E08, 0xFF371800, 0xFF242400, 0xFF102F00, 0xFF023500, 0xFF00330E, 0xFF002B32, 0xFF000000, 0xFF000000, 0xFF000000,
        0xFF989898, 0xFF335696, 0xFF4847AC, 0xFF613CAA, 0xFF77368F, 0xFF833864, 0xFF814038, 0xFF734E18, 0xFF5C5D09, 0xFF43690A, 0xFF30701D, 0xFF266E40, 0xFF27646D, 0xFF161616, 0xFF000000, 0xFF000000,
        0xFF989898, 0xFF6C7C97, 0xFF7675A0, 0xFF81709F, 0xFF8A6D94, 0xFF8F6E82, 0xFF8E726E, 0xFF88785E, 0xFF7E7F56, 0xFF738457, 0xFF6A8761, 0xFF658672, 0xFF668286, 0xFF5E5E5E, 0xFF000000, 0xFF000000
};

void NES_present(physical_io_device &device, void *out_buf, u32 x_offset, u32 y_offset, u32 out_width, u32 out_height, const jsm_present_context *ctx)
{
    u32* img32 = calc_start_pos(out_buf, x_offset, y_offset, out_width);
    u32 stride = calc_stride(out_width, 256);
    const u32 default_buffer = device.display.active_draw_buffer ^ 1;

    for (u32 nes_y = 0; nes_y < 240; nes_y++) {
        u32 nesyw = nes_y * 256;
        for (u32 nes_x = 0; nes_x < 256; nes_x++) {
            u32 b_nes = (nesyw + nes_x);

            u16* neso = present_buffer<u16>(device, ctx, nes_y, nes_x, default_buffer);
            u32 r = to_RGBA(NES_palette[neso[b_nes]]);
            *img32 = r;
            img32++;
        }
        img32 += stride;
    }
}

#if EMUSYNE_HAS_CORE(commodore64)
void c64_present(physical_io_device &device, void *out_buf, u32 out_width, u32 out_height, u32 is_event_view_present, const jsm_present_context *ctx) {
    u32 *img32 = static_cast<u32 *>(out_buf);
    const u32 default_buffer = device.display.active_draw_buffer ^ 1;

    u32 xsize = device.display.pixelometry.cols.max_visible;
    u32 ysize = device.display.pixelometry.rows.max_visible;
    u32 palette[16];
    for (u32 i = 0; i < 16; i++) {
        palette[i] = VIC2::color::pepto::get_abgr(i, 1, 50, 100, 50);
    }

    for (u32 ry = 0; ry < ysize; ry++) {
        u32 y = ry;
        u32 *line_out_ptr = img32 + (ry * out_width);
        for (u32 rx = 0; rx < xsize; rx++) {
            u32 x = rx;
            u32 di = ((y * xsize) + x);
            u8 *c64o = present_buffer<u8>(device, ctx, y, x, default_buffer);
            u8 c = c64o[di];
            //if (c == 0xBBE) printf("\nTO SCREEN: %08x", nds_to_screen(c));

            *(line_out_ptr++) = palette[c & 15];
            //*(line_out_ptr++) = 0xFF808080;
        }
    }
}
#endif

void neogeo_present(physical_io_device &device, void *out_buf, u32 out_width, u32 out_height, u32 is_event_view_present, const jsm_present_context *ctx) {
    // always 320x224
    u32 *img32 = static_cast<u32 *>(out_buf);
    const u32 default_buffer = device.display.active_draw_buffer ^ 1;

    for (u32 ry = 0; ry < 224; ry++) {
        u32 *line_out = img32 + (ry * out_width);
        for (u32 rx = 0; rx < 320; rx++) {
            u32 *ngo = present_buffer<u32>(device, ctx, ry, rx, default_buffer);
            u32 *line_in = ngo + (ry * 320);
            u32 c = line_in[rx];
            line_out[rx] = neogeo_to_screen(c);
        }
    }
}

void ngp_present(physical_io_device &device, void *out_buf, u32 out_width, u32 out_height, u32, jsm::systems kind) {
    // Always 160x152. The KxGE writes one finished hardware pixel per dot into the u16 line
    // buffer; how to expand it to RGBA depends on the graphics engine:
    //   - NEOGEO_POCKET_COLOR (K2GE): a 12-bit color-palette value, R/G/B 4 bits each.
    //   - NEOGEO_POCKET       (K1GE): a 3-bit gray shade (0 = lightest .. 7 = darkest).
    u32 *img32 = static_cast<u32 *>(out_buf);
    const u32 default_buffer = device.display.active_draw_buffer ^ 1;
    const u16 *kgeo = static_cast<const u16 *>(device.display.output[default_buffer]);
    const bool color = (kind == jsm::systems::NEOGEO_POCKET_COLOR);

    for (u32 y = 0; y < KXGE::DISP_HEIGHT; y++) {
        u32 *line_out = img32 + (y * out_width);
        const u16 *line_in = kgeo + (y * KXGE::DISP_WIDTH);
        for (u32 x = 0; x < KXGE::DISP_WIDTH; x++) {
            u16 v = line_in[x];
            u32 r, g, b;
            if (color) {
                r = (v >> 0) & 0x0F;
                g = (v >> 4) & 0x0F;
                b = (v >> 8) & 0x0F;
                r = (r << 4) | r;   // 4-bit -> 8-bit
                g = (g << 4) | g;
                b = (b << 4) | b;
            } else {
                u32 s = v & 7;
                r = g = b = ((7 - s) * 255) / 7; // shade 0 = lightest (rear-most), 7 = darkest
            }
            line_out[x] = make_rgba(r, g, b);
        }
    }
}

void PS1_present(physical_io_device &device, void *out_buf, u32 out_width, u32 out_height, u32 is_event_view_present, u32 &outcols, u32 &outrows) {
    u32 *img32 = static_cast<u32 *>(out_buf);

    outcols = device.display.cur_output_width;
    outrows = device.display.cur_output_height;

    if (device.display.cur_output_interlaced) {
        const u32 field_rows = outrows >> 1;
        u32 *fbuf[2] = {static_cast<u32 *>(device.display.output[0]),
                         static_cast<u32 *>(device.display.output[1])};
        for (u32 fy = 0; fy < field_rows; fy++) {
            for (u32 f = 0; f < 2; f++) {
                const u32 *src = fbuf[f] + (fy * 640);
                u32 *dst = img32 + (static_cast<size_t>((fy << 1) | f) * out_width);
                for (u32 rx = 0; rx < outcols; rx++) dst[rx] = src[rx];
            }
        }
        return;
    }

    u32 *ps1o = static_cast<u32 *>(device.display.output[device.display.active_draw_buffer ^ 1]);
    for (u32 ry = 0; ry < outrows; ry++) {
        u32 y = ry;
        u32 *line_out_ptr = img32 + (ry * out_width);

        for (u32 rx = 0; rx < outcols; rx++) {
            u32 x = rx;
            u32 di = ((y * 640) + x);
            u32 c = ps1o[di];
            //ps1o++;
            //if (c == 0xBBE) printf("\nTO SCREEN: %08x", nds_to_screen(c));
            //if (rx == 10) *line_out_ptr++ = 0xFFFFFFFF;
            *(line_out_ptr++) = c;
            //*(line_out_ptr++) = 0xFF808080;
        }
    }

}

void NDS_present(physical_io_device &device, void *out_buf, u32 out_width, u32 out_height, u32 is_event_view_present, const jsm_present_context *ctx)
{
    u32 *img32 = static_cast<u32 *>(out_buf);
    const u32 default_buffer = device.display.active_draw_buffer ^ 1;

    for (u32 ry = 0; ry < 192; ry++) {
        u32 y = ry;
        u32 *line_out_ptr = img32 + (ry * out_width);
        for (u32 rx = 0; rx < 256; rx++) {
            u32 x = rx;
            u32 di = ((y * 256) + x);
            u32 *gbao = present_buffer<u32>(device, ctx, y, x, default_buffer);
            u32 c = gbao[di];
            *(line_out_ptr++) = nds_to_screen(c);
        }
    }
}


void GBA_present(physical_io_device &device, void *out_buf, u32 out_width, u32 out_height, u32 is_event_view_present, const jsm_present_context *ctx)
{
    u32 *img32 = (u32 *) out_buf;
    const u32 default_buffer = device.display.active_draw_buffer ^ 1;

    for (u32 ry = 0; ry < 160; ry++) {
        u32 y = ry;
        u32 *line_out_ptr = img32 + (ry * out_width);
        for (u32 rx = 0; rx < 240; rx++) {
            u32 x = rx;
            u32 di = ((y * 240) + x);

            u16 *gbao = present_buffer<u16>(device, ctx, y, x, default_buffer);
            u32 color = gba_to_screen(gbao[di]);
            *line_out_ptr = color;
            line_out_ptr++;
        }
    }
}

// Thanks to Ares for this table
static u32 genesis_color_lookup[4][8] =  {
        {  0,  29,  52,  70,  87, 101, 116, 130},  //shadow
        {  0,  52,  87, 116, 144, 172, 206, 255},  //normal
        {130, 144, 158, 172, 187, 206, 228, 255},  //highlight
        {0,0,0,0,0,0,0,0}
};


void tg16_present(physical_io_device &device, void *out_buf, u32 out_width, u32 out_height, u32 is_event_view_present, events_view *evp, const jsm_present_context *ctx)
{
    const u32 default_buffer = device.display.active_draw_buffer ^ 1;
    u32 w = out_width;//256 - (overscan_left + overscan_right);
    u32 xsize = HUC6260::CYCLE_PER_LINE;
    u32 *img32 = static_cast<u32 *>(out_buf);
    i32 x_start = 0;
    if (is_event_view_present) {
        xsize = HUC6260::CYCLE_PER_LINE;
        u32 *o = static_cast<u32 *>(out_buf);
        u32 max = out_width * out_height;
        for (u32 i = 0; i < max; i++) {
            *o = 0xFF000000;
            o++;
        }
        //memset(out_buf, 0, out_width*out_height*4);
    }
    // TODO: update this for variable screen sizes
    for (u32 ry = 0; ry < 242; ry++) {
        if (is_event_view_present) {
            //x_start = evp->master_clocks.draw_starts[evp->master_clocks.front_buffer][ry] - evp->master_clocks.lines[evp->master_clocks.front_buffer][ry];
            // Now, account for draw offset in buffer
            // OFFSET 180
            // XSTART 192
            //x_start += HUC6260::DRAW_OFFSET;
            assert(x_start >= 0);
            assert(x_start < HUC6260::CYCLE_PER_LINE);
        }
        u32 y = ry;
        u32 outyw = y * w;
        for (u32 rx = 0; rx < HUC6260::CYCLE_PER_LINE; rx++) {
            u32 outx = rx + x_start;
            if (outx >= xsize) break;
            u32 di = ((y * HUC6260::CYCLE_PER_LINE) + rx);
            u32 b_out = outyw + outx;
            u16 *tg16o = present_buffer<u16>(device, ctx, y, rx, default_buffer);
            u32 color = tg16o[di];
            if (color & 0x8000) {
                img32[b_out] = tg16_to_screen_mono(color);
            }
            else {
                img32[b_out] = tg16_to_screen(color);
            }
            // GRB
        }
    }
}


void snes_present(physical_io_device &device, void *out_buf, u32 out_width, u32 out_height, u32 is_event_view_present, const jsm_present_context *ctx)
{
    const u32 default_buffer = device.display.active_draw_buffer ^ 1;
    //u16 *geno = (u16 *)device.display.output[0];
    u32 w = out_width;//256 - (overscan_left + overscan_right);
    u32 *img32 = (u32 *) out_buf;
    if (is_event_view_present) memset(out_buf, 0, out_width*out_height*4);

    const u32 ih = device.display.cur_output_height;
    if (ih && !is_event_view_present) {
        const u32 field_rows = ih >> 1;
        const u16 *fbuf[2] = {static_cast<u16 *>(device.display.output[0]),
                               static_cast<u16 *>(device.display.output[1])};
        for (u32 fy = 0; fy < field_rows; fy++) {
            for (u32 f = 0; f < 2; f++) {
                const u16 *src = fbuf[f] + (fy * 512);
                u32 *dst = img32 + (static_cast<size_t>((fy << 1) | f) * w);
                for (u32 x = 0; x < 512; x++) dst[x] = gba_to_screen(src[x]);
            }
        }
        return;
    }

    for (u32 ry = 0; ry < 224; ry++) {
        u32 y = ry;
        u32 outyw = y * w;
        for (u32 rx = 0; rx < 512; rx++) {
            u32 x = rx;
            u32 di = ((y * 512) + x);
            u32 b_out;
            if (is_event_view_present) b_out = outyw + (x >> 1);
            else b_out = outyw + x;
            u16 *sneso = present_buffer<u16>(device, ctx, y, x, default_buffer);
            u32 color = sneso[di];
            img32[b_out] = gba_to_screen(color);
        }
    }
}

void CASIO_PV1000_present(physical_io_device &device, void *out_buf, u32 out_width, u32 out_height, const jsm_present_context *ctx) {
    const u32 default_buffer = device.display.active_draw_buffer ^ 1;
    //u16 *geno = (u16 *)device.display.output[0];
    u32 w = out_width;//256 - (overscan_left + overscan_right);
    u32 *out32 = static_cast<u32 *>(out_buf);

    for (u32 y = 0; y < 192; y++) {
        u32 *out_line = out32 + (w * y);
        for (u32 x = 0; x < 256; x++) {
            u8 *pvo = present_buffer<u8>(device, ctx, y, x, default_buffer);
            u8 *in_line = pvo + (256 * y);
            u32 color = 0xFF000000;
            u8 b = in_line[x];
            if (b & 1) color |= 0x000000FF;
            if (b & 2) color |= 0x0000FF00;
            if (b & 4) color |= 0x00FF0000;
            out_line[x] = color;
        }
    }

}


static inline void genesis_put_pixel(u16 color, u8 *o)
{
    u32 r, g, b;
    if (color & 0x8000) {
        u32 b5 = (color >> 10) & 0x1F, g5 = (color >> 5) & 0x1F, r5 = color & 0x1F;
        r = (r5 << 3) | (r5 >> 2);
        g = (g5 << 3) | (g5 >> 2);
        b = (b5 << 3) | (b5 >> 2);
    } else {
        u32 mode = (color >> 10) & 3;
        u32 c = color & 0x1FF;
        b = genesis_color_lookup[mode][(c >> 6) & 7];
        g = genesis_color_lookup[mode][(c >> 3) & 7];
        r = genesis_color_lookup[mode][(c >> 0) & 7];
    }
    o[0] = static_cast<u8>(r); o[1] = static_cast<u8>(g); o[2] = static_cast<u8>(b); o[3] = 255;
}

void genesis_present(physical_io_device &device, void *out_buf, u32 out_width, u32 out_height, u32 is_event_view_present, const jsm_present_context *ctx)
{
    const u32 default_buffer = device.display.active_draw_buffer ^ 1;
    const u32 w = out_width;
    u8 *img8 = static_cast<u8 *>(out_buf);
    if (is_event_view_present) memset(out_buf, 0, out_width*out_height*4);

    const u32 ih = device.display.cur_output_height;
    if (ih && !is_event_view_present) {
        const u32 field_rows = ih >> 1;
        const u16 *fbuf[2] = {static_cast<u16 *>(device.display.output[0]),
                               static_cast<u16 *>(device.display.output[1])};
        for (u32 fy = 0; fy < field_rows; fy++) {
            for (u32 f = 0; f < 2; f++) {
                const u16 *src = fbuf[f] + (fy * 1280);
                u8 *dst = img8 + (static_cast<size_t>((fy << 1) | f) * w) * 4;
                for (u32 x = 0; x < 1280; x++) genesis_put_pixel(src[x], dst + x * 4);
            }
        }
        return;
    }

    // Clamp to the output buffer's actual row count. Writing a
    // fixed 240 overran the buffer by up to 16 rows -- benign on the macOS/Linux heap, a hard crash on Win64.
    const u32 row_lim = (out_height < 240) ? out_height : 240;
    for (u32 ry = 0; ry < row_lim; ry++) {
        u32 y = ry;
        u32 outyw = y * w;
        for (u32 rx = 0; rx < 1280; rx++) {
            u32 x = rx;
            u32 di = ((y * 1280) + x);
            u32 b_out;
            if (is_event_view_present) b_out = (outyw + (x >> 2)) * 4;
            else b_out = (outyw + x) * 4;

            u16 *geno = present_buffer<u16>(device, ctx, y, x, default_buffer);
            genesis_put_pixel(geno[di], &img8[b_out]);
            if (is_event_view_present) {
                rx += 3;
            }
        }
    }
}


void SMS_present(physical_io_device &device, void *out_buf, u32 x_offset, u32 y_offset, u32 out_width, u32 out_height, const jsm_present_context *ctx)
{
    u32* img32 = calc_start_pos(out_buf, x_offset, y_offset, out_width);
    u32 stride = calc_stride(out_width, 256);
    const u32 default_buffer = device.display.active_draw_buffer ^ 1;

    for (u32 y = 0; y < 192; /*data.bottom_rendered_line; */ y++) {
        for (u32 x = 0; x < 256; x++) {
            u32 di = ((y * 256) + x);

            u16 *smso = present_buffer<u16>(device, ctx, y, x, default_buffer);
            u32 color = smso[di];
            u32 r, g, b;
            b = ((color >> 4) & 3) * 0x55;
            g = ((color >> 2) & 3) * 0x55;
            r = (color & 3) * 0x55;

            u8 *img8 = reinterpret_cast<u8 *>(img32);
            img8[0] = r;
            img8[1] = g;
            img8[2] = b;
            img8[3] = 255;
            img32++;
        }
        img32 += stride;
    }
}


void GG_present(physical_io_device &device, void *out_buf, u32 x_offset, u32 y_offset, u32 out_width, u32 out_height, const jsm_present_context *ctx) {
    u32 *img32 = calc_start_pos(out_buf, x_offset, y_offset, out_width);
    u32 stride = calc_stride(out_width, 160);
    const u32 default_buffer = device.display.active_draw_buffer ^ 1;

    // 160x144
    for (u32 y = 0; y < 144; /*data.bottom_rendered_line; */ y++) {
        for (u32 x = 0; x < 160; x++) {
            u32 di = ((y + 24) * 256) + (x + 48);

            u16 *smso = present_buffer<u16>(device, ctx, y, x, default_buffer);
            u32 color = smso[di];
            u32 r, g, b;
            b = (color & 0x0F) * 0x11;
            g = ((color >> 4) & 0x0F) * 0x11;
            r = ((color >> 8) & 0x0F) * 0x11;

            u8 *img8 = (u8 *) img32;
            img8[0] = b;
            img8[1] = g;
            img8[2] = r;

            img8[3] = 255;
            img32++;
        }
        img32 += stride;
    }
}


void DC_present(physical_io_device &device, void *out_buf, u32 out_width, u32 out_height, u32 &outcols, u32 &outrows)
{
    u32 *dco = (u32 *)device.display.output[0];
    outcols = device.display.cur_output_width;
    outrows = device.display.cur_output_height;

    if (device.display.kind == jsm::LCD || !dco) return;

    u32 w = out_width;
    u32 *img32 = static_cast<u32 *>(out_buf);
    for (u32 ry = 0; ry < 480; /*data.bottom_rendered_line; */ ry++) {
        u32 y = ry;
        u32 outyw = y * w;
        for (u32 rx = 0; rx < 640; rx++) {
            u32 x = rx;
            u32 di = ((y * 640) + x);
            u32 b_out = (outyw + x);

            u32 color = dco[di];
            img32[b_out] = 0xFF000000 | color;
        }
    }
}

void jsm_present(jsm_system *jsm, jsm::systems which, physical_io_device &display, void *out_buf, u32 x_offset, u32 y_offset, u32 out_width, u32 out_height, events_view *ev, u32 &outcols, u32 &outrows, bool &updated_uv, const jsm_present_context *ctx)
{
    u32 is_event_view_present = ev != nullptr;
    const jsm_present_context *present_ctx = is_event_view_present ? nullptr : ctx;
    switch(which) {
        case jsm::systems::NEOGEO_AES:
        case jsm::systems::NEOGEO_MVS:
            neogeo_present(display, out_buf, out_width, out_height, is_event_view_present, present_ctx);
            break;
        case jsm::systems::NEOGEO_POCKET:
        case jsm::systems::NEOGEO_POCKET_COLOR:
            ngp_present(display, out_buf, out_width, out_height, is_event_view_present, which);
            break;
        case jsm::systems::PS1:
        case jsm::systems::PS1_PAL:
            updated_uv = true;
            PS1_present(display, out_buf, out_width, out_height, is_event_view_present, outcols, outrows);
            break;
        case jsm::systems::GBA:
            GBA_present(display, out_buf, out_width, out_height, is_event_view_present, present_ctx);
            break;
        case jsm::systems::NDS:
            NDS_present(display, out_buf, out_width, out_height, is_event_view_present, present_ctx);
            break;
#if EMUSYNE_HAS_CORE(commodore64)
        case jsm::systems::COMMODORE64:
        case jsm::systems::COMMODORE64_PAL:
            c64_present(display, out_buf, out_width, out_height, is_event_view_present, present_ctx);
            break;
#endif
        case jsm::systems::SNES:
        case jsm::systems::SNES_PAL:
            snes_present(display, out_buf, out_width, out_height, is_event_view_present, present_ctx);
            if (!is_event_view_present && display.display.cur_output_height) {
                outcols = display.display.cur_output_width;
                outrows = display.display.cur_output_height;
                updated_uv = true;
            }
            break;
        case jsm::systems::TURBOGRAFX16:
        case jsm::systems::TURBOGRAFX16_ARCADE_CD:
        case jsm::systems::TURBOGRAFX16_CD:
        case jsm::systems::SUPERGRAFX:
            tg16_present(display, out_buf, out_width, out_height, is_event_view_present, ev, present_ctx);
            break;
        case jsm::systems::GENESIS_USA:
        case jsm::systems::GENESIS_JAP:
        case jsm::systems::MEGADRIVE_PAL:
        case jsm::systems::SEGA_32X:
        case jsm::systems::MEGADRIVE_PAL_32X:
            genesis_present(display, out_buf, out_width, out_height, is_event_view_present, present_ctx);
            if (!is_event_view_present && display.display.cur_output_height) {
                outcols = display.display.cur_output_width;
                outrows = display.display.cur_output_height;
                updated_uv = true;
            }
            break;
        case jsm::systems::DMG:
            DMG_present(display, out_buf, x_offset, y_offset, out_width, out_height, is_event_view_present, present_ctx);
            break;
        case jsm::systems::GBC:
            GBC_present(display, out_buf, x_offset, y_offset, out_width, out_height, is_event_view_present, present_ctx);
            break;
        case jsm::systems::NES:
        case jsm::systems::NES_PAL:
            NES_present(display, out_buf, x_offset, y_offset, out_width, out_height, present_ctx);
            break;
        case jsm::systems::CASIO_PV1000:
            CASIO_PV1000_present(display, out_buf, out_width, out_height, present_ctx);
            break;
        case jsm::systems::XBOX360:
        case jsm::systems::XBOX: {
            // The Xbox's TV surface holds X8R8G8B8 words, as the Xbox 360's picture does.
            const u32 width = std::min(out_width, display.display.cur_output_width);
            const u32 height = std::min(out_height, display.display.cur_output_height);
            const u32 stride = display.display.pixelometry.cols.max_visible;
            outcols = display.display.cur_output_width;
            outrows = display.display.cur_output_height;
            memset(out_buf, 0, static_cast<size_t>(out_width) * out_height * 4);
            for (u32 y = 0; y < height; ++y) {
                const u32 *src = present_buffer<u32>(display, present_ctx, y, 0,
                    display.display.active_draw_buffer ^ 1) + static_cast<size_t>(y) * stride;
                u32 *dst = static_cast<u32 *>(out_buf) + static_cast<size_t>(y) * out_width;
                for (u32 x = 0; x < width; ++x)
                    dst[x] = make_rgba((src[x] >> 16) & 0xff, (src[x] >> 8) & 0xff, src[x] & 0xff);
            }
            break;
        }
        case jsm::systems::PC386:
        case jsm::systems::PC_EARLY:
            pc386_present(display, out_buf, out_width, out_height, present_ctx);
            break;
        case jsm::systems::MAC128K:
        case jsm::systems::MAC512K:
        case jsm::systems::MACPLUS_1MB:
        case jsm::systems::POWERBOOK100:
            mac512k_present(display, out_buf, out_width, out_height, present_ctx);
            break;
        case jsm::systems::QUADRA700:
            quadra_present(display, out_buf, out_width, out_height, present_ctx);
            break;
        case jsm::systems::SG1000:
        case jsm::systems::SMS1:
        case jsm::systems::SMS2:
        case jsm::systems::SG1000_PAL:
        case jsm::systems::SMS1_PAL:
        case jsm::systems::SMS2_PAL:
            SMS_present(display, out_buf, x_offset, y_offset, out_width, out_height, present_ctx);
            break;
        case jsm::systems::GG:
            GG_present(display, out_buf, x_offset, y_offset, out_width, out_height, present_ctx);
            break;
        case jsm::systems::DREAMCAST:
            updated_uv = true;
            DC_present(display, out_buf, out_width, out_height, outcols, outrows);
            break;
        case jsm::systems::ATARI2600:
        case jsm::systems::ATARI2600_PAL:
            atari2600_present(display, out_buf, out_width, out_height, which == jsm::systems::ATARI2600_PAL, present_ctx);
            break;
        case jsm::systems::APPLEIIe:
            apple2_present(display, out_buf, x_offset, y_offset, out_width, out_height, present_ctx);
            break;
        case jsm::systems::GALAKSIJA:
            galaksija_present(display, out_buf, out_width, out_height, present_ctx);
            break;
        case jsm::systems::COSMAC_VIP:
            cosmac_vip_present(display, out_buf,out_width, out_height, present_ctx);
            break;
        case jsm::systems::ZX_SPECTRUM_48K:
        case jsm::systems::ZX_SPECTRUM_128K:
            zx_spectrum_present(display, out_buf, out_width, out_height, present_ctx);
            break;
        default:
            printf("\nUNKNOWN PRESENT!");
            break;
    }
}
