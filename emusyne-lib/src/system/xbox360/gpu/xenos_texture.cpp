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

// A component of `bits` bits widened to `top` (255 or 65535): to 8 bits by repeating its top bits,
// to 16 exactly (rounded to nearest).
u32 widen(u32 v, u32 bits, u32 top) {
    const u32 max = (1u << bits) - 1;
    if (top == 255 && bits >= 4) return (v << (8 - bits)) | (v >> (2 * bits - 8));
    return (v * top + max / 2) / max;
}

// The colour block's first word (after the swap): its endpoints' four colours, each as red, green,
// blue and alpha from 0 to `top`, the steps between them rounded to nearest at that precision.
void colour_block(u32 w0, bool four_always, u32 top, u32 colours[4][4]) {
    const u32 c0 = w0 & 0xffff, c1 = w0 >> 16;
    const u32 a[3] = {widen((c0 >> 11) & 31, 5, top), widen((c0 >> 5) & 63, 6, top), widen(c0 & 31, 5, top)};
    const u32 b[3] = {widen((c1 >> 11) & 31, 5, top), widen((c1 >> 5) & 63, 6, top), widen(c1 & 31, 5, top)};
    for (u32 k = 0; k < 3; ++k) {
        colours[0][k] = a[k];
        colours[1][k] = b[k];
        if (four_always || c0 > c1) {
            colours[2][k] = (2 * a[k] + b[k] + 1) / 3;
            colours[3][k] = (a[k] + 2 * b[k] + 1) / 3;
        } else {
            colours[2][k] = (a[k] + b[k] + 1) / 2;
            colours[3][k] = 0;
        }
    }
    colours[0][3] = colours[1][3] = colours[2][3] = top;
    colours[3][3] = four_always || c0 > c1 ? top : 0;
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

u32 volume_stride(u32 format, u32 pitch, u32 height, bool tiled) {
    return tiled ? face_stride(surface_bytes(format, pitch, height, true)) : slice_stride(format, pitch, height, false);
}

bool packed_place(u32 width, u32 height, u32 level, u32 block, u32 &x_blocks, u32 &y_blocks) {
    const auto log2_ceil = [](u32 v) { return v <= 1 ? 0u : 32u - static_cast<u32>(std::countl_zero(v - 1)); };
    const u32 lw = log2_ceil(width), lh = log2_ceil(height), smaller = std::min(lw, lh);
    x_blocks = y_blocks = 0;
    if (smaller > 4 + level) return false;
    const u32 first = smaller > 4 ? smaller - 4 : 0, n = level - first;
    // The first three: 16, 8, 4 blocks along the shorter side's axis from the origin (a wider than
    // tall tail stacks them down, the rest across); then each half the one before along the longer
    // side's.
    if (n < 3) {
        if (lw > lh) y_blocks = 16u >> n;
        else x_blocks = 16u >> n;
    } else if (lw > lh) {
        x_blocks = (1u << (lw - first)) >> (n - 2);
    } else {
        y_blocks = (1u << (lh - first)) >> (n - 2);
    }
    x_blocks -= x_blocks % block, y_blocks -= y_blocks % block;
    return true;
}

u32 mip_levels(u32 format, u32 width, u32 height, bool tiled, bool packed, u32 max_level, mip_level *out, u32 layers) {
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
        offset += m.bytes * layers;
    }
    // The packed tail after level 0: one surface from where its first level would start (its size
    // and pitch that level's), each of its levels at its place. (A tail from level 0, the base's own
    // surface, holds its levels there: not listed.)
    if (packed && packed_level >= 1 && packed_level < 32) {
        const u32 tail_last = std::min({max_level, levels_for_size, MAX_MIP_LEVELS});
        const u32 w = std::max(pow2_w >> packed_level, 1u), h = std::max(pow2_h >> packed_level, 1u);
        u32 pitch_blocks = ((w + block - 1) / block + 31) & ~31u;
        const u32 rows_blocks = ((h + block - 1) / block + 31) & ~31u;
        u32 row_bytes = pitch_blocks * block_bytes;
        if (!tiled) row_bytes = (row_bytes + 255) & ~255u, pitch_blocks = row_bytes / block_bytes;
        const u32 bytes = (row_bytes * rows_blocks + 0xfffu) & ~0xfffu;
        for (u32 level = packed_level; level <= tail_last && n < MAX_MIP_LEVELS; ++level) {
            u32 xb = 0, yb = 0;
            packed_place(width, height, level, block, xb, yb);
            mip_level &m = out[n++];
            m.offset = offset;
            m.pitch = pitch_blocks * block;
            m.rows = rows_blocks * block;
            m.width = std::max(width >> level, 1u);
            m.height = std::max(height >> level, 1u);
            m.bytes = bytes;
            m.x = xb;
            m.y = yb;
        }
    }
    return n;
}

namespace {
// The 32-bit words (as the endian swap takes them) that hold a surface's texels from (x, y) on, `from` bytes on in the region.
void mark_texels(std::vector<bool> &words, u32 format, u32 pitch, u32 x, u32 y, u32 width, u32 height, bool tiled, u32 from) {
    const bool compressed = texture_compressed(format);
    const u32 log2 = compressed ? block_bytes_log2(format) : texel_bytes_log2(format), block = compressed ? 4 : 1;
    const u32 wide = compressed ? (pitch + 3) / 4 : pitch, x_end = (x + width + block - 1) / block, y_end = (y + height + block - 1) / block;
    for (u32 by = y / block; by < y_end; ++by)
        for (u32 bx = x / block; bx < x_end; ++bx) {
            const u32 at = from + ((tiled ? tiled_offset_2d(bx, by, wide, log2) : by * wide + bx) << log2);
            for (u32 w = at / 4; w <= (at + (1u << log2) - 1) / 4; ++w)
                if (w < words.size()) words[w] = true;
        }
}
// Their ranges; none where they are near enough the whole region.
std::vector<byte_range> marked_ranges(const std::vector<bool> &words, u32 bytes) {
    std::vector<byte_range> out;
    u64 total = 0;
    for (u32 w = 0; w < words.size(); ++w) {
        if (!words[w]) continue;
        const u32 begin = w;
        while (w < words.size() && words[w]) ++w;
        const u32 n = std::min(w * 4, bytes) - begin * 4;
        out.push_back({begin * 4, n}), total += n;
    }
    if (total * 8 >= u64{bytes} * 7) out.clear();
    return out;
}
} // namespace

texel_map map_texels(u32 format, u32 pitch, u32 width, u32 height, u32 base_x, u32 base_y, bool tiled, u32 faces, u32 gap, u32 bytes,
                     const mip_level *levels, u32 count, u32 mip_bytes) {
    texel_map map;
    if (bytes <= TEXEL_MAP_LIMIT) {
        std::vector<bool> words((bytes + 3) / 4);
        for (u32 face = 0; face < faces; ++face) mark_texels(words, format, pitch, base_x, base_y, width, height, tiled, face * gap);
        map.base = marked_ranges(words, bytes);
    }
    // From the first level with room to spare to the end (a packed tail's levels at one offset, marked together).
    for (u32 first = 0; first < count; ++first) {
        const u32 from = levels[first].offset, rest = mip_bytes - from;
        if (rest > TEXEL_MAP_LIMIT || (first && from == levels[first - 1].offset)) continue;
        const auto mark = [&](u32 end, u32 size) {
            std::vector<bool> words((size + 3) / 4);
            for (u32 k = first; k < end; ++k)
                for (u32 face = 0; face < faces; ++face)
                    mark_texels(words, format, levels[k].pitch, levels[k].x, levels[k].y, levels[k].width, levels[k].height, tiled,
                                levels[k].offset - from + face * levels[k].bytes);
            return marked_ranges(words, size);
        };
        u32 end = first + 1;
        while (end < count && levels[end].offset == from) ++end;
        if (mark(end, levels[first].bytes * faces).empty()) continue; // (full: it counts whole, with those before it)
        map.mips = mark(count, rest), map.mips_from = from;
        break;
    }
    return map;
}

void decode_packed16(u32 format, const u8 *bytes, size_t size, u32 pitch, u32 width, u32 height, u32 endian, bool tiled, u32 *out) {
    const auto widen = [](u32 c, u32 bits) { return bits == 1 ? c * 255 : bits == 4 ? c * 17 : (c << (8 - bits)) | (c >> (2 * bits - 8)); };
    for (u32 y = 0; y < height; ++y)
        for (u32 x = 0; x < width; ++x) {
            const size_t at = 2 * size_t{tiled ? tiled_offset_2d(x, y, pitch, 1) : y * pitch + x};
            u32 word = 0;
            if ((at & ~size_t{3}) + 4 <= size) std::memcpy(&word, bytes + (at & ~size_t{3}), 4);
            const u32 v = (swap_word(word, endian) >> (8 * (at & 2))) & 0xffff;
            u32 r, g, b, a;
            if (format == TF_4_4_4_4) r = widen(v & 15, 4), g = widen((v >> 4) & 15, 4), b = widen((v >> 8) & 15, 4), a = widen(v >> 12, 4);
            else if (format == TF_1_5_5_5) r = widen(v & 31, 5), g = widen((v >> 5) & 31, 5), b = widen((v >> 10) & 31, 5), a = widen(v >> 15, 1);
            else if (format == TF_5_6_5) r = widen(v & 31, 5), g = widen((v >> 5) & 63, 6), b = widen(v >> 11, 5), a = b;
            else r = widen(v & 31, 5), g = widen((v >> 5) & 31, 5), b = widen(v >> 10, 6), a = b;
            out[size_t{y} * width + x] = r | g << 8 | b << 16 | a << 24;
        }
}

u32 compressed_bytes(u32 format, u32 pitch, u32 height, bool tiled) {
    const u32 log2 = block_bytes_log2(format), blocks_wide = (pitch + 3) / 4, blocks_high = (height + 3) / 4;
    return tiled ? tiled_bytes_2d(blocks_wide, blocks_high, log2) : (blocks_wide * blocks_high) << log2;
}

// A DXT5 alpha block (its two words after the swap): the eight values (0 to `top`) and the 3-bit
// indices; the endpoints compared as stored, the steps rounded to nearest at `top`'s precision.
// Signed endpoints are moved up by 128 (`flip` 0x80) and come out so: their order and the steps between them are the same.
static void alpha_block(u32 w0, u32 w1, u32 top, u32 values[8], u64 &bits, u32 flip = 0) {
    const u32 s0 = (w0 & 0xff) ^ flip, s1 = ((w0 >> 8) & 0xff) ^ flip, a0 = s0 * (top / 255), a1 = s1 * (top / 255);
    bits = (u64{w0} >> 16) | (u64{w1} << 16);
    values[0] = a0;
    values[1] = a1;
    if (s0 > s1) {
        for (u32 k = 1; k < 7; ++k) values[k + 1] = ((7 - k) * a0 + k * a1 + 3) / 7;
    } else {
        for (u32 k = 1; k < 5; ++k) values[k + 1] = ((5 - k) * a0 + k * a1 + 2) / 5;
        values[6] = 0;
        values[7] = top;
    }
}

// The blocks decoded into texels of T (u32: RGBA8; u64: RGBA16), red in the lowest component.
template <typename T>
static void decode_blocks(u32 format, const u8 *bytes, size_t size, u32 pitch, u32 width, u32 height, u32 endian, bool tiled, T *out, bool as_signed = false) {
    constexpr u32 shift = sizeof(T) == 8 ? 16 : 8, top = sizeof(T) == 8 ? 65535 : 255;
    const auto pack = [](u32 r, u32 g, u32 b, u32 a) { return T{r} | T{g} << shift | T{b} << (2 * shift) | T{a} << (3 * shift); };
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
                xs[0] = ((w[0] >> 8) & 0xff) * (top / 255), ys[0] = (w[0] & 0xff) * (top / 255);
                xs[1] = (w[0] >> 24) * (top / 255), ys[1] = ((w[0] >> 16) & 0xff) * (top / 255);
                xs[2] = (2 * xs[0] + xs[1] + 1) / 3, ys[2] = (2 * ys[0] + ys[1] + 1) / 3;
                xs[3] = (xs[0] + 2 * xs[1] + 1) / 3, ys[3] = (ys[0] + 2 * ys[1] + 1) / 3;
                for (u32 ty = 0; ty < 4; ++ty)
                    for (u32 tx = 0; tx < 4; ++tx) {
                        const u32 x = bx * 4 + tx, y = by * 4 + ty;
                        if (x >= width || y >= height) continue;
                        const u32 i = (w[1] >> (2 * (ty * 4 + tx))) & 3;
                        out[y * width + x] = pack(xs[i], ys[i], 0, top);
                    }
                continue;
            }
            // The one- and two-channel formats: red (and DXN's green), blue 0, alpha 1 (as k_8).
            if (format == TF_DXN || format == TF_DXT3A || format == TF_DXT5A) {
                u32 red[8]{}, green[8]{};
                u64 red_bits = 0, green_bits = 0;
                const u32 flip = as_signed ? 0x80 : 0;
                if (format != TF_DXT3A) alpha_block(w[0], w[1], top, red, red_bits, flip);
                if (format == TF_DXN) alpha_block(w[2], w[3], top, green, green_bits, flip);
                for (u32 ty = 0; ty < 4; ++ty)
                    for (u32 tx = 0; tx < 4; ++tx) {
                        const u32 x = bx * 4 + tx, y = by * 4 + ty;
                        if (x >= width || y >= height) continue;
                        const u32 t = ty * 4 + tx;
                        const u32 r = format == TF_DXT3A ? ((t < 8 ? w[0] >> (4 * t) : w[1] >> (4 * (t - 8))) & 15) * (top / 15)
                                                         : red[(red_bits >> (3 * t)) & 7];
                        const u32 g = format == TF_DXN ? green[(green_bits >> (3 * t)) & 7] : 0;
                        out[y * width + x] = pack(r ^ flip, g ^ flip, 0, top);
                    }
                continue;
            }
            // The colour block is the last 8 bytes; DXT2/3's alpha (4 bits a texel) or DXT4/5's
            // (two endpoints and 3-bit indices) the first 8.
            const u32 cw0 = format == TF_DXT1 ? w[0] : w[2], cw1 = format == TF_DXT1 ? w[1] : w[3];
            u32 colours[4][4];
            colour_block(cw0, format != TF_DXT1, top, colours);
            u32 alphas[8]{};
            u64 alpha_bits = 0;
            if (format == TF_DXT4_5) alpha_block(w[0], w[1], top, alphas, alpha_bits);
            for (u32 ty = 0; ty < 4; ++ty)
                for (u32 tx = 0; tx < 4; ++tx) {
                    const u32 x = bx * 4 + tx, y = by * 4 + ty;
                    if (x >= width || y >= height) continue;
                    const u32 t = ty * 4 + tx;
                    const u32 *c = colours[(cw1 >> (2 * t)) & 3];
                    u32 alpha = c[3];
                    if (format == TF_DXT2_3) alpha = ((t < 8 ? w[0] >> (4 * t) : w[1] >> (4 * (t - 8))) & 15) * (top / 15);
                    else if (format == TF_DXT4_5) alpha = alphas[(alpha_bits >> (3 * t)) & 7];
                    out[y * width + x] = pack(c[0], c[1], c[2], alpha);
                }
        }
}

void untile_blocks(u32 format, const u8 *bytes, size_t size, u32 pitch, u32 x, u32 y, u32 width, u32 height, u32 endian, bool tiled, u8 *out) {
    const u32 log2 = block_bytes_log2(format), block = 1u << log2, blocks_wide = (pitch + 3) / 4;
    for (u32 by = y / 4; by * 4 < y + height; ++by)
        for (u32 bx = x / 4; bx * 4 < x + width; ++bx, out += block) {
            const u32 index = tiled ? tiled_offset_2d(bx, by, blocks_wide, log2) : by * blocks_wide + bx;
            const size_t at = size_t{index} << log2;
            u32 w[4]{};
            if (at + block <= size) std::memcpy(w, bytes + at, block);
            for (u32 i = 0; i < block / 4; ++i) w[i] = swap_word(w[i], endian);
            std::memcpy(out, w, block);
        }
}

void decode_compressed(u32 format, const u8 *bytes, size_t size, u32 pitch, u32 width, u32 height, u32 endian, bool tiled,
                       u32 *out, bool as_signed) {
    report_unmodelled("xbox360 Xenos GPU",
                      "DXT colours and alphas between the endpoints rounded to nearest (the S3TC formulas); Xenos's own rounding is not sourced");
    decode_blocks<u32>(as16_base(format), bytes, size, pitch, width, height, endian, tiled, out, as_signed);
}

void decode_compressed16(u32 format, const u8 *bytes, size_t size, u32 pitch, u32 width, u32 height, u32 endian, bool tiled,
                         u64 *out) {
    report_unmodelled("xbox360 Xenos GPU", "\"as 16:16:16:16\" DXT: the palette's steps rounded to nearest at 16 bits (inferred: the "
                                           "chip filters these at 16 bits; its palette's precision is not sourced)");
    decode_blocks<u64>(as16_base(format), bytes, size, pitch, width, height, endian, tiled, out);
}

} // namespace XBOX360::XENOS
