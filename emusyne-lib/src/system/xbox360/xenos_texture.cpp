// Xenos's block-compressed textures (xenos_texture.h).
#include "xenos_texture.h"

#include <algorithm>
#include <bit>
#include <cstring>

#include "helpers/report_unmodelled.h"
#include "xenos_tiling.h"

namespace XBOX360::XENOS {

namespace {

u32 swap_word(u32 v, u32 mode) {
    switch (mode & 3) {
        case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
        case 2: return std::byteswap(v);
        case 3: return (v << 16) | (v >> 16);
        default: return v;
    }
}

// A 5:6:5 colour widened to 8 bits a channel by repeating its top bits.
void expand565(u32 c, u32 rgb[3]) {
    const u32 r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
    rgb[0] = (r << 3) | (r >> 2);
    rgb[1] = (g << 2) | (g >> 4);
    rgb[2] = (b << 3) | (b >> 2);
}

// The colour block's first word (after the swap): its endpoints' four colours, RGBA8.
void colour_block(u32 w0, bool four_always, u32 colours[4]) {
    const u32 c0 = w0 & 0xffff, c1 = w0 >> 16;
    u32 a[3], b[3];
    expand565(c0, a);
    expand565(c1, b);
    const auto pack = [](u32 r, u32 g, u32 bl, u32 al) { return r | (g << 8) | (bl << 16) | (al << 24); };
    colours[0] = pack(a[0], a[1], a[2], 255);
    colours[1] = pack(b[0], b[1], b[2], 255);
    if (four_always || c0 > c1) {
        colours[2] = pack((2 * a[0] + b[0] + 1) / 3, (2 * a[1] + b[1] + 1) / 3, (2 * a[2] + b[2] + 1) / 3, 255);
        colours[3] = pack((a[0] + 2 * b[0] + 1) / 3, (a[1] + 2 * b[1] + 1) / 3, (a[2] + 2 * b[2] + 1) / 3, 255);
    } else {
        colours[2] = pack((a[0] + b[0] + 1) / 2, (a[1] + b[1] + 1) / 2, (a[2] + b[2] + 1) / 2, 255);
        colours[3] = 0;
    }
}

} // namespace

u32 surface_bytes(u32 format, u32 pitch, u32 height, bool tiled) {
    if (texture_compressed(format)) return compressed_bytes(format, pitch, height, tiled);
    const u32 log2 = texel_bytes_log2(format);
    return tiled ? tiled_bytes_2d(pitch, height, log2) : (pitch * height) << log2;
}

u32 slice_stride(u32 format, u32 pitch, u32 height, bool tiled) {
    const u32 block = texture_compressed(format) ? 4 : 1;
    const u32 rows = ((height + block - 1) / block + 31) & ~31u;
    return face_stride(surface_bytes(format, pitch, rows * block, tiled));
}

u32 mip_levels(u32 format, u32 width, u32 height, bool tiled, bool packed, u32 max_level, mip_level *out) {
    if (!width || !height) return 0;
    const bool compressed = texture_compressed(format);
    const u32 block = compressed ? 4 : 1, block_bytes = 1u << (compressed ? block_bytes_log2(format) : texel_bytes_log2(format));
    const auto log2_ceil = [](u32 v) { return v <= 1 ? 0u : 32u - static_cast<u32>(std::countl_zero(v - 1)); };
    const u32 smaller = log2_ceil(std::min(width, height));
    const u32 packed_level = packed ? (smaller > 4 ? smaller - 4 : 0) : 32;
    const u32 levels_for_size = 31u - static_cast<u32>(std::countl_zero(std::max(width, height)));
    const u32 last = std::min({max_level, levels_for_size, packed_level ? packed_level - 1 : 0u, MAX_MIP_LEVELS});
    const u32 pow2_w = std::bit_ceil(width), pow2_h = std::bit_ceil(height);
    u32 n = 0, offset = 0;
    for (u32 level = 1; level <= last; ++level) {
        const u32 w = std::max(pow2_w >> level, 1u), h = std::max(pow2_h >> level, 1u);
        u32 pitch_blocks = ((w + block - 1) / block + 31) & ~31u;
        const u32 rows_blocks = ((h + block - 1) / block + 31) & ~31u;
        u32 row_bytes = pitch_blocks * block_bytes;
        if (!tiled) row_bytes = (row_bytes + 255) & ~255u, pitch_blocks = row_bytes / block_bytes;
        mip_level &m = out[n++];
        m.offset = offset;
        m.pitch = pitch_blocks * block;
        m.rows = rows_blocks * block;
        m.width = std::max(width >> level, 1u);
        m.height = std::max(height >> level, 1u);
        m.bytes = (row_bytes * rows_blocks + 0xfffu) & ~0xfffu;
        offset += m.bytes;
    }
    return n;
}

u32 compressed_bytes(u32 format, u32 pitch, u32 height, bool tiled) {
    const u32 log2 = block_bytes_log2(format), blocks_wide = (pitch + 3) / 4, blocks_high = (height + 3) / 4;
    return tiled ? tiled_bytes_2d(blocks_wide, blocks_high, log2) : (blocks_wide * blocks_high) << log2;
}

// A DXT5 alpha block (its two words after the swap): the eight values and the 3-bit indices.
static void alpha_block(u32 w0, u32 w1, u32 values[8], u64 &bits) {
    const u32 a0 = w0 & 0xff, a1 = (w0 >> 8) & 0xff;
    bits = (u64{w0} >> 16) | (u64{w1} << 16);
    values[0] = a0;
    values[1] = a1;
    if (a0 > a1) {
        for (u32 k = 1; k < 7; ++k) values[k + 1] = ((7 - k) * a0 + k * a1 + 3) / 7;
    } else {
        for (u32 k = 1; k < 5; ++k) values[k + 1] = ((5 - k) * a0 + k * a1 + 2) / 5;
        values[6] = 0;
        values[7] = 255;
    }
}

void decode_compressed(u32 format, const u8 *bytes, size_t size, u32 pitch, u32 width, u32 height, u32 endian, bool tiled,
                       u32 *out) {
    report_unmodelled("xbox360 Xenos GPU",
                      "DXT colours and alphas between the endpoints rounded to nearest (the S3TC formulas); Xenos's own rounding is not sourced");
    const u32 log2 = block_bytes_log2(format), block = 1u << log2, blocks_wide = (pitch + 3) / 4;
    for (u32 by = 0; by * 4 < height; ++by)
        for (u32 bx = 0; bx * 4 < width; ++bx) {
            const u32 index = tiled ? tiled_offset_2d(bx, by, blocks_wide, log2) : by * blocks_wide + bx;
            const size_t at = size_t{index} << log2;
            u32 w[4]{};
            if (at + block <= size) std::memcpy(w, bytes + at, block);
            for (u32 i = 0; i < block / 4; ++i) w[i] = swap_word(w[i], endian);
            // CTX1 (a two-channel normal map's): its two endpoints in the first word after the swap,
            // each 16 bits with red in the high byte and green the low (endpoint 0 the low half),
            // 2-bit indices in the second (texel t at bits 2t), the palette the endpoints and the
            // points a third and two thirds between them, always four (Xenia's notes on the layout,
            // from a game's use of it; documentation only, not checked on a console). Red, green,
            // blue 0, alpha 1, as the other two-channel formats.
            if (format == TF_CTX1) {
                report_unmodelled("xbox360 Xenos GPU", "CTX1: its endpoints' byte order and the palette's rounding from Xenia's notes, "
                                                       "not checked on a console");
                u32 xs[4], ys[4];
                xs[0] = (w[0] >> 8) & 0xff, ys[0] = w[0] & 0xff, xs[1] = w[0] >> 24, ys[1] = (w[0] >> 16) & 0xff;
                xs[2] = (2 * xs[0] + xs[1] + 1) / 3, ys[2] = (2 * ys[0] + ys[1] + 1) / 3;
                xs[3] = (xs[0] + 2 * xs[1] + 1) / 3, ys[3] = (ys[0] + 2 * ys[1] + 1) / 3;
                for (u32 ty = 0; ty < 4; ++ty)
                    for (u32 tx = 0; tx < 4; ++tx) {
                        const u32 x = bx * 4 + tx, y = by * 4 + ty;
                        if (x >= width || y >= height) continue;
                        const u32 i = (w[1] >> (2 * (ty * 4 + tx))) & 3;
                        out[y * width + x] = 0xff000000u | (ys[i] << 8) | xs[i];
                    }
                continue;
            }
            // The one- and two-channel formats: red (and DXN's green), blue 0, alpha 1 (as k_8).
            if (format == TF_DXN || format == TF_DXT3A || format == TF_DXT5A) {
                u32 red[8]{}, green[8]{};
                u64 red_bits = 0, green_bits = 0;
                if (format != TF_DXT3A) alpha_block(w[0], w[1], red, red_bits);
                if (format == TF_DXN) alpha_block(w[2], w[3], green, green_bits);
                for (u32 ty = 0; ty < 4; ++ty)
                    for (u32 tx = 0; tx < 4; ++tx) {
                        const u32 x = bx * 4 + tx, y = by * 4 + ty;
                        if (x >= width || y >= height) continue;
                        const u32 t = ty * 4 + tx;
                        const u32 r = format == TF_DXT3A ? ((t < 8 ? w[0] >> (4 * t) : w[1] >> (4 * (t - 8))) & 15) * 17
                                                         : red[(red_bits >> (3 * t)) & 7];
                        const u32 g = format == TF_DXN ? green[(green_bits >> (3 * t)) & 7] : 0;
                        out[y * width + x] = 0xff000000u | (g << 8) | r;
                    }
                continue;
            }
            // The colour block is the last 8 bytes; DXT2/3's alpha (4 bits a texel) or DXT4/5's
            // (two endpoints and 3-bit indices) the first 8.
            const u32 cw0 = format == TF_DXT1 ? w[0] : w[2], cw1 = format == TF_DXT1 ? w[1] : w[3];
            u32 colours[4];
            colour_block(cw0, format != TF_DXT1, colours);
            u32 alphas[8]{};
            u64 alpha_bits = 0;
            if (format == TF_DXT4_5) alpha_block(w[0], w[1], alphas, alpha_bits);
            for (u32 ty = 0; ty < 4; ++ty)
                for (u32 tx = 0; tx < 4; ++tx) {
                    const u32 x = bx * 4 + tx, y = by * 4 + ty;
                    if (x >= width || y >= height) continue;
                    const u32 t = ty * 4 + tx;
                    u32 texel = colours[(cw1 >> (2 * t)) & 3];
                    if (format == TF_DXT2_3) {
                        const u32 nibble = (t < 8 ? w[0] >> (4 * t) : w[1] >> (4 * (t - 8))) & 15;
                        texel = (texel & 0xffffffu) | ((nibble * 17) << 24);
                    } else if (format == TF_DXT4_5) {
                        texel = (texel & 0xffffffu) | (alphas[(alpha_bits >> (3 * t)) & 7] << 24);
                    }
                    out[y * width + x] = texel;
                }
        }
}

} // namespace XBOX360::XENOS
