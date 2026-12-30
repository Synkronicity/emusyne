#include "format.h"
#include "swizzle.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <utility>
#include <vector>

namespace NVxx {
u32 texel_bytes(u32 color) {
    switch (color) {
        case 0x06: case 0x07: case 0x12: case 0x1e: case 0x3a: case 0x3b: case 0x3c: case 0x3f: case 0x40: case 0x41:
        case 0x2a: case 0x2b: case 0x2e: case 0x2f: // depth X8_Y24
        case 0x33: case 0x36: // YB16_YA16
            return 4;
        case 0x02: case 0x03: case 0x04: case 0x05: case 0x10: case 0x11: case 0x1c: case 0x1d:
        case 0x2c: case 0x2d: case 0x30: case 0x31: // depth Y16
        case 0x32: case 0x35: // Y16
        case 0x1a: case 0x20: // A8Y8
        case 0x24: case 0x25: // 4:2:2, a pair of texels in four bytes
        case 0x17: case 0x28: case 0x29: // G8B8, R8B8
        case 0x27: // R6G5B5
            return 2;
        default:
            return 1;
    }
}

u32 block_bytes(u32 color) {
    switch (color) {
        case 0x0c: return 8;
        case 0x0e: case 0x0f: return 16;
        default: return 0;
    }
}

bool linear_format(u32 color) {
    switch (color) {
        case 0x10: case 0x11: case 0x12: case 0x13: case 0x17:
        case 0x1b: case 0x1c: case 0x1d: case 0x1e: case 0x1f:
        case 0x20: case 0x24: case 0x25: case 0x2e: case 0x2f:
        case 0x30: case 0x31: case 0x35: case 0x36: case 0x3f: case 0x40:
        case 0x41: return true;
        default: return false;
    }
}

u32 depth_texture_bits(u32 color) {
    switch (color) {
        case 0x2a: case 0x2b: case 0x2e: case 0x2f: return 24;
        case 0x2c: case 0x2d: case 0x30: case 0x31: return 16;
        default: return 0;
    }
}

bool depth_texture_floating(u32 color) {
    return color == 0x2b || color == 0x2d || color == 0x2f || color == 0x31;
}

f32 clear_depth(u32 format, u32 zstencil) {
    const u32 zeta = (format >> 4) & 0xf;
    const bool z16 = (zeta & 3) == 1;
    const u32 raw = z16 ? zstencil & 0xffff : zstencil >> 8;
    const f32 most = zeta_most[zeta];
    if (!(format & graphics::float_zeta)) return std::clamp(static_cast<f32>(raw) / most, 0.f, 1.f);
    if (z16) return raw ? std::bit_cast<f32>((raw << 11) + 0x3c000000) / most : 0.f;
    // 1e30 lies between two of Z24's floats. Depths drop to the one below, which is the buffer's greatest.
    return raw >= std::bit_cast<u32>(most) >> 7 ? 1.f : std::bit_cast<f32>(raw << 7) / most;
}

u32 stored_depth(u32 format, f32 depth) {
    const u32 zeta = (format >> 4) & 0xf;
    const bool z16 = (zeta & 3) == 1;
    const u32 greatest = z16 ? 0xffff : 0xffffff;
    const f32 value = std::clamp(depth, 0.f, 1.f) * zeta_most[zeta];
    if (!(format & graphics::float_zeta)) return static_cast<u32>(std::lround(value));
    if (value <= 0.f) return 0;
    const u32 bits = std::bit_cast<u32>(value);
    if (z16) return bits < 0x3c000000 ? 0 : std::min((bits - 0x3c000000) >> 11, greatest);
    return std::min(bits >> 7, greatest);
}

size_t texture_layout::level_bytes(u32 level) const {
    if (linear) return static_cast<size_t>(pitch) * height;
    const size_t slices = std::max(depth >> level, 1u);
    if (block)
        return static_cast<size_t>((std::max(width >> level, 1u) + 3) / 4) * ((std::max(height >> level, 1u) + 3) / 4) * block *
               slices;
    return static_cast<size_t>(std::max(width >> level, 1u)) * std::max(height >> level, 1u) * texel * slices;
}

texture_layout layout_of(const graphics::tex_stage_t &stage) {
    texture_layout t;
    t.color = (stage.format >> 8) & 0xff;
    t.linear = linear_format(t.color);
    t.cube = (stage.format & (1u << 2)) != 0;
    t.faces = t.cube ? 6 : 1;
    t.volume = ((stage.format >> 4) & 0xf) == 3 && !t.linear && !t.cube;
    const u32 lp = stage.format >> 28;
    t.depth = t.volume ? (lp <= 9 ? 1u << lp : 0) : 1;
    const u32 lu = (stage.format >> 20) & 0xf, lv = (stage.format >> 24) & 0xf;
    // Up to 4096 on a side.
    t.width = t.linear ? stage.image_rect >> 16 : (lu <= 12 ? 1u << lu : 0);
    t.height = t.linear ? stage.image_rect & 0xffff : (lv <= 12 ? 1u << lv : 0);
    t.texel = texel_bytes(t.color);
    t.block = block_bytes(t.color);
    t.pitch = t.linear ? stage.control1 >> 16 : t.width * t.texel;
    if (!t.linear && t.width && t.height && t.depth)
        t.levels = std::min(std::max((stage.format >> 16) & 0xf, 1u),
                            static_cast<u32>(std::bit_width(std::max({t.width, t.height, t.depth}))));
    t.inner_width = t.width;
    t.inner_height = t.height;
    t.border = t.cube && !t.linear && t.width && t.height && !(stage.format & 8);
    if (t.border) {
        // Each level is stored with a border. Only the first is read (NVxx_renderer::make_state reports more).
        const auto stored = [](u32 side) { return std::max(side * 2, 16u); };
        const u32 levels = std::exchange(t.levels, 1);
        for (u32 level = 0; level < levels; ++level) {
            t.width = stored(std::max(t.inner_width >> level, 1u));
            t.height = stored(std::max(t.inner_height >> level, 1u));
            t.face_bytes += t.level_bytes(0);
        }
        t.width = stored(t.inner_width);
        t.height = stored(t.inner_height);
        t.pitch = t.width * t.texel;
    } else {
        for (u32 level = 0; level < t.levels; ++level) t.face_bytes += t.level_bytes(level);
    }
    if (t.cube) t.face_bytes = (t.face_bytes + 127) & ~static_cast<size_t>(127);
    return t;
}

namespace {
// S3TC: a block's two R5G6B5 endpoints and the four colours its 2-bit indices choose between. Four
// interpolated colours when DXT1 with colour0 > colour1, and every DXT2-5 block, else the midpoint
// and transparent black. S3TC leaves the rounding to the implementation.
void s3tc_palette(const u8 *block, bool dxt1, u8 (&colours)[4][4]) {
    const u32 c0 = static_cast<u32>(block[0]) | static_cast<u32>(block[1]) << 8, c1 = static_cast<u32>(block[2]) | static_cast<u32>(block[3]) << 8;
    const auto expand = [](u32 c, u8(&rgba)[4]) {
        const u32 r = c >> 11 & 31, g = c >> 5 & 63, b = c & 31;
        rgba[0] = static_cast<u8>(r << 3 | r >> 2);
        rgba[1] = static_cast<u8>(g << 2 | g >> 4);
        rgba[2] = static_cast<u8>(b << 3 | b >> 2);
        rgba[3] = 255;
    };
    expand(c0, colours[0]);
    expand(c1, colours[1]);
    const bool four_colour = !dxt1 || c0 > c1;
    for (u32 i = 0; i < 3; ++i) {
        const u32 a = colours[0][i], b = colours[1][i];
        if (four_colour) {
            colours[2][i] = static_cast<u8>((2 * a + b + 1) / 3);
            colours[3][i] = static_cast<u8>((a + 2 * b + 1) / 3);
        } else {
            colours[2][i] = static_cast<u8>((a + b + 1) / 2);
            colours[3][i] = 0;
        }
    }
    colours[2][3] = 255;
    colours[3][3] = four_colour ? 255 : 0;
}

// The compressed formats: rows of 4x4 blocks, each an 8-byte colour block (DXT1), after an 8-byte
// alpha block of 4-bit alphas (DXT2/3) or of two endpoint alphas and 3-bit indices (DXT4/5). Levels
// smaller than a block take its top-left texels.
void decode_s3tc(u32 color, const u8 *source, u32 w, u32 h, u8 *out) {
    const u32 bytes = block_bytes(color), across = (w + 3) / 4;
    for (u32 by = 0; by < (h + 3) / 4; ++by)
        for (u32 bx = 0; bx < across; ++bx) {
            const u8 *block = source + (static_cast<size_t>(by) * across + bx) * bytes;
            const u8 *colour_block = color == 0x0c ? block : block + 8;
            u8 colours[4][4];
            s3tc_palette(colour_block, color == 0x0c, colours);
            const u32 indices = static_cast<u32>(colour_block[4]) | static_cast<u32>(colour_block[5]) << 8 | static_cast<u32>(colour_block[6]) << 16 |
                                static_cast<u32>(colour_block[7]) << 24;
            u8 alphas[8]{};
            u64 alpha_indices = 0;
            if (color == 0x0f) {
                alphas[0] = block[0];
                alphas[1] = block[1];
                for (u32 i = 0; i < 6; ++i) alpha_indices |= static_cast<u64>(block[2 + i]) << (8 * i);
                const u32 a0 = block[0], a1 = block[1];
                if (a0 > a1) {
                    for (u32 i = 1; i < 7; ++i) alphas[i + 1] = static_cast<u8>(((7 - i) * a0 + i * a1 + 3) / 7);
                } else {
                    for (u32 i = 1; i < 5; ++i) alphas[i + 1] = static_cast<u8>(((5 - i) * a0 + i * a1 + 2) / 5);
                    alphas[6] = 0;
                    alphas[7] = 255;
                }
            }
            for (u32 y = 0; y < 4; ++y)
                for (u32 x = 0; x < 4; ++x) {
                    const u32 px = bx * 4 + x, py = by * 4 + y;
                    if (px >= w || py >= h) continue;
                    const u32 texel = y * 4 + x;
                    u8 *pixel = out + (static_cast<size_t>(py) * w + px) * 4;
                    const u8 *chosen = colours[(indices >> (2 * texel)) & 3];
                    pixel[0] = chosen[0];
                    pixel[1] = chosen[1];
                    pixel[2] = chosen[2];
                    pixel[3] = chosen[3];
                    if (color == 0x0e) pixel[3] = static_cast<u8>(((block[texel / 2] >> (4 * (texel & 1))) & 15) * 17);
                    else if (color == 0x0f) pixel[3] = alphas[(alpha_indices >> (3 * texel)) & 7];
                }
        }
}
}

bool texel_byte_order(u32 color, u8 (&byte_of)[4]) {
    switch (color) {
        case 0x06: case 0x12: byte_of[0] = 2; byte_of[1] = 1; byte_of[2] = 0; byte_of[3] = 3; return true;
        case 0x07: case 0x1e: byte_of[0] = 2; byte_of[1] = 1; byte_of[2] = 0; byte_of[3] = 4; return true;
        case 0x3a: case 0x3f: byte_of[0] = 0; byte_of[1] = 1; byte_of[2] = 2; byte_of[3] = 3; return true;
        case 0x3b: case 0x40: byte_of[0] = 1; byte_of[1] = 2; byte_of[2] = 3; byte_of[3] = 0; return true;
        case 0x3c: case 0x41: byte_of[0] = 3; byte_of[1] = 2; byte_of[2] = 1; byte_of[3] = 0; return true;
        default: return false;
    }
}

bool decode_volume_texels(u32 color, const u8 *source, u32 w, u32 h, u32 d, const u8 *palette, u32 palette_entries,
                          u8 *out) {
    const size_t slice_texels = static_cast<size_t>(w) * h;
    if (const u32 bytes = block_bytes(color)) {
        const u32 across = (w + 3) / 4, down = (h + 3) / 4;
        std::vector<u8> slice(static_cast<size_t>(across) * down * bytes);
        for (u32 z = 0; z < d; ++z) {
            const u32 group = z / 4, group_depth = std::min(4u, d - group * 4), within = z % 4;
            const u8 *group_blocks = source + static_cast<size_t>(group) * 4 * across * down * bytes;
            for (u32 block = 0; block < across * down; ++block)
                std::memcpy(slice.data() + static_cast<size_t>(block) * bytes,
                            group_blocks + (static_cast<size_t>(block) * group_depth + within) * bytes, bytes);
            decode_s3tc(color, slice.data(), w, h, out + z * slice_texels * 4);
        }
        return true;
    }
    if (linear_format(color)) return false;
    const u32 bytes = texel_bytes(color);
    std::vector<u8> slices;
    unswizzle_volume(source, w, h, d, bytes, slices);
    for (u32 z = 0; z < d; ++z)
        if (!decode_texels(color, true, w * bytes, slices.data() + z * slice_texels * bytes, w, h, palette,
                           palette_entries, out + z * slice_texels * 4))
            return false;
    return true;
}

u32 texture_words(u32 color) {
    return color == 0x32 || color == 0x35 ? 1 : color == 0x33 || color == 0x36 ? 2 : 0;
}

bool decode_words(u32 words, bool linear, u32 pitch, const u8 *source, u32 w, u32 h, u8 *out) {
    const size_t row = static_cast<size_t>(w) * words * 2;
    if (!linear) {
        std::vector<u8> raw;
        unswizzle(source, w, h, words * 2, raw);
        std::memcpy(out, raw.data(), row * h);
        return true;
    }
    if (pitch < row) return false;
    for (u32 y = 0; y < h; ++y) std::memcpy(out + y * row, source + static_cast<size_t>(y) * pitch, row);
    return true;
}

bool decode_texels(u32 color, bool linear, u32 pitch, const u8 *source, u32 w, u32 h, const u8 *palette,
                   u32 palette_entries, u8 *out) {
    std::vector<u8> raw;
    const auto rows = [&](u32 bytes) {
        if (!linear) {
            unswizzle(source, w, h, bytes, raw);
            return true;
        }
        if (pitch < w * bytes) return false;
        raw.resize(static_cast<size_t>(w) * h * bytes);
        for (u32 y = 0; y < h; ++y)
            std::memcpy(raw.data() + static_cast<size_t>(y) * w * bytes, source + static_cast<size_t>(y) * pitch, static_cast<size_t>(w) * bytes);
        return true;
    };
    switch (color) {
        case 0x0c: case 0x0e: case 0x0f:
            decode_s3tc(color, source, w, h, out);
            return true;
        case 0x06: case 0x07: case 0x3a: case 0x3b: case 0x3c: {
            u8 byte_of[4];
            texel_byte_order(color, byte_of);
            if (!rows(4)) return false;
            for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i)
                for (u32 channel = 0; channel < 4; ++channel)
                    out[i * 4 + channel] = byte_of[channel] < 4 ? raw[i * 4 + byte_of[channel]] : 255;
            return true;
        }
        case 0x0b:
            // I8 through the stage's palette, SET_TEXTURE_PALETTE: 256 >> LENGTH entries at a
            // 64-byte-aligned offset.
            if (!palette || !palette_entries || !rows(1)) return false;
            for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
                const u8 *entry = palette + static_cast<size_t>(raw[i] < palette_entries ? raw[i] : 0) * 4;
                out[i * 4 + 0] = entry[2];
                out[i * 4 + 1] = entry[1];
                out[i * 4 + 2] = entry[0];
                out[i * 4 + 3] = entry[3];
            }
            return true;
        case 0x00: case 0x01: case 0x13: case 0x19: case 0x1a: case 0x1b: case 0x1f: case 0x20: {
            // Luminance and alpha, swizzled and linear: Y8 (00h, 13h) the luminance in each colour
            // channel, opaque; AY8 (01h, 1Bh) the one byte as luminance and alpha both; A8 (19h,
            // 1Fh) alpha over white; A8Y8 (1Ah, 20h) a word of luminance (bits 7:0) and alpha (15:8).
            const u32 bytes = texel_bytes(color);
            if (!rows(bytes)) return false;
            const bool alpha_only = color == 0x19 || color == 0x1f, both = color == 0x01 || color == 0x1b;
            for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
                const u8 low = raw[i * bytes];
                u8 *pixel = out + i * 4;
                pixel[0] = pixel[1] = pixel[2] = alpha_only ? 255 : low;
                pixel[3] = bytes == 2 ? raw[i * 2 + 1] : alpha_only || both ? low : 255;
            }
            return true;
        }
        case 0x32: case 0x35: {
            // Y16, swizzled (32h) and linear (35h): a 16-bit luminance in each color channel, opaque.
            if (!rows(2)) return false;
            for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
                const u32 luminance = static_cast<u32>(raw[i * 2]) | static_cast<u32>(raw[i * 2 + 1]) << 8;
                u8 *pixel = out + i * 4;
                pixel[0] = pixel[1] = pixel[2] = static_cast<u8>((luminance * 255 + 32767) / 65535);
                pixel[3] = 255;
            }
            return true;
        }
        case 0x17: case 0x28: case 0x29: {
            // Two 8-bit channels a texel, the low byte blue: G8B8 (17h linear, 28h swizzled; Direct3D's
            // V8U8 bump maps, U in blue) reads green in its alpha and blue in its red too, R8B8 (29h)
            // red in its alpha and blue in its green.
            if (!rows(2)) return false;
            const bool r8b8 = color == 0x29;
            for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
                const u8 low = raw[i * 2], high = raw[i * 2 + 1];
                u8 *pixel = out + i * 4;
                pixel[0] = r8b8 ? high : low;
                pixel[1] = r8b8 ? low : high;
                pixel[2] = low;
                pixel[3] = high;
            }
            return true;
        }
        case 0x27: {
            // R6G5B5, Direct3D's L6V5U5 bump maps: luminance in red, bits 15:10, unsigned;
            // V in green (9:5) and U in blue (4:0), two's complement. Opaque.
            if (!rows(2)) return false;
            const auto widen_signed = [](u32 v) {
                const i32 value = static_cast<i32>(v & 15) - static_cast<i32>(v & 16);
                return static_cast<u8>(static_cast<i8>(value < 0 ? value * 8 : value * 127 / 15));
            };
            for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
                const u32 v = static_cast<u32>(raw[i * 2]) | static_cast<u32>(raw[i * 2 + 1]) << 8;
                u8 *pixel = out + i * 4;
                pixel[0] = static_cast<u8>((v >> 10) * 255 / 63);
                pixel[1] = widen_signed(v >> 5 & 31);
                pixel[2] = widen_signed(v & 31);
                pixel[3] = 255;
            }
            return true;
        }
        case 0x30:
            if (pitch < w * 2) return false;
            for (u32 y = 0; y < h; ++y) for (u32 x = 0; x < w; ++x) {
                u16 depth{};
                std::memcpy(&depth, source + static_cast<size_t>(y) * pitch + x * 2, 2);
                const size_t i = (static_cast<size_t>(y) * w + x) * 4;
                out[i + 0] = out[i + 1] = out[i + 2] = static_cast<u8>(depth >> 8);
                out[i + 3] = 255;
            }
            return true;
        case 0x24: case 0x25: {
            // Linear 4:2:2, two texels in four bytes sharing their chroma: YUY2 (24h: Y0 U Y1 V, the
            // CR8YB8CB8YA8 word) and UYVY (25h: U Y0 V Y1, YB8CR8YA8CB8). Read as stored, Y in red, Cb in green and
            // Cr in blue: CONTROL0's COLOR_SPACE_CONVERT turns the combiners' output into RGB, not the texel.
            if (pitch < ((w + 1) & ~1u) * 2) return false;
            const bool yuy2 = color == 0x24;
            for (u32 y = 0; y < h; ++y) for (u32 x = 0; x < w; ++x) {
                const u8 *pair = source + static_cast<size_t>(y) * pitch + (x & ~1u) * 2;
                const i32 luma = yuy2 ? pair[(x & 1) * 2] : pair[(x & 1) * 2 + 1];
                const i32 u = yuy2 ? pair[1] : pair[0], v = yuy2 ? pair[3] : pair[2];
                u8 *texel = out + (static_cast<size_t>(y) * w + x) * 4;
                texel[0] = static_cast<u8>(luma);
                texel[1] = static_cast<u8>(u);
                texel[2] = static_cast<u8>(v);
                texel[3] = 255;
            }
            return true;
        }
        case 0x12: case 0x1e: case 0x3f: case 0x40: case 0x41: {
            if (pitch < w * 4) return false;
            u8 byte_of[4];
            texel_byte_order(color, byte_of);
            for (u32 y = 0; y < h; ++y) for (u32 x = 0; x < w; ++x) {
                const u8 *texel = source + static_cast<size_t>(y) * pitch + x * 4;
                const size_t i = (static_cast<size_t>(y) * w + x) * 4;
                for (u32 channel = 0; channel < 4; ++channel) out[i + channel] = byte_of[channel] < 4 ? texel[byte_of[channel]] : 255;
            }
            return true;
        }
        default:
            break;
    }
    // The 16-bit formats, swizzled (2-5) and linear (10h, 11h, 1Ch, 1Dh): A1R5G5B5, X1R5G5B5,
    // A4R4G4B4 and R5G6B5.
    u32 kind = 0;
    switch (color) {
        case 0x02: case 0x10: kind = 1; break; // A1R5G5B5
        case 0x03: case 0x1c: kind = 2; break; // X1R5G5B5
        case 0x04: case 0x1d: kind = 3; break; // A4R4G4B4
        case 0x05: case 0x11: kind = 4; break; // R5G6B5
        default: return false;
    }
    if (!rows(2)) return false;
    const auto five = [](u32 v) { return static_cast<u8>(v << 3 | v >> 2); };
    for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
        const u32 v = static_cast<u32>(raw[i * 2]) | static_cast<u32>(raw[i * 2 + 1]) << 8;
        u8 *pixel = out + i * 4;
        switch (kind) {
            case 1: case 2:
                pixel[0] = five(v >> 10 & 31);
                pixel[1] = five(v >> 5 & 31);
                pixel[2] = five(v & 31);
                pixel[3] = kind == 2 || (v & 0x8000) ? 255 : 0;
                break;
            case 3:
                pixel[0] = static_cast<u8>((v >> 8 & 15) * 17);
                pixel[1] = static_cast<u8>((v >> 4 & 15) * 17);
                pixel[2] = static_cast<u8>((v & 15) * 17);
                pixel[3] = static_cast<u8>((v >> 12) * 17);
                break;
            default:
                pixel[0] = five(v >> 11 & 31);
                pixel[1] = static_cast<u8>((v >> 5 & 63) << 2 | (v >> 5 & 63) >> 4);
                pixel[2] = five(v & 31);
                pixel[3] = 255;
                break;
        }
    }
    return true;
}
}
