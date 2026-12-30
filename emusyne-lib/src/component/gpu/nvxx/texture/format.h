#pragma once
#include "helpers/int.h"
#include "../pgraph/pgraph.h"
#include <array>

namespace NVxx {
// Kelvin texture formats: TEX_FORMAT's COLOR, bits 15:8.

u32 texel_bytes(u32 color);
// 4x4 block of the compressed formats: DXT1 0Ch, DXT2/3 0Eh, DXT4/5 0Fh.
u32 block_bytes(u32 color);
bool linear_format(u32 color);
// A shadow map: the depth formats, swizzled X8_Y24 2Ah (2Bh float) and Y16 2Ch (2Dh float), linear
// X8_Y24 2Eh (2Fh float) and Y16 30h (31h float), whose texels a stage compares against its R/Q in the
// format's own units: SHADOW_DEPTH_FUNC. A float format's units are its float depths (zeta_most).
u32 depth_texture_bits(u32 color);
bool depth_texture_floating(u32 color);

// The greatest depth of a zeta format, the surface format's bits 7:4, in its units: Z16 and Z24S8, then as
// floats (float_zeta), both without a sign: Z16's 4 bits of exponent start at 2^-7, and Z24's are 8 as a
// single's, of which Direct3D uses up to 1e30.
inline constexpr std::array<f32, 16> zeta_most = [] {
    std::array<f32, 16> most{};
    most.fill(16777215.f);
    most[1] = 65535.f;
    most[5] = 511.9375f;
    most[6] = 1e30f;
    return most;
}();
// A CLEAR_SURFACE's depth, of that greatest one.
f32 clear_depth(u32 format, u32 zstencil);
// What a zeta's memory holds for a depth of that greatest one: Z16's 16 bits, or Z24S8's 24 above the stencil byte.
u32 stored_depth(u32 format, f32 depth);

// The 32-bit colour formats, swizzled and linear: which byte of the little-endian texel word holds red,
// green, blue and alpha. Their names give the channels from the most significant byte down, as
// Direct3D's do: A8R8G8B8 (06h, 12h) has alpha in byte 3 and blue in byte 0, A8B8G8R8 (3Ah, 3Fh) red
// in byte 0, B8G8R8A8 (3Bh, 40h) and R8G8B8A8 (3Ch, 41h) alpha in byte 0. X8R8G8B8 (07h, 1Eh) has no
// alpha: it reads 1 whatever byte 3 holds, given as byte 4. False for any other format.
bool texel_byte_order(u32 color, u8 (&byte_of)[4]);
inline u32 texel_order_index(const u8 (&byte_of)[4]) {
    return byte_of[3] == 4 ? 4 : byte_of[3] == 3 ? (byte_of[0] == 2 ? 0 : 1) : (byte_of[0] == 1 ? 2 : 3);
}

// A swizzled texture stores its mip levels one after another, each half the last down to 1x1, and
// a cube map its faces likewise, each face 128-byte aligned; a linear texture is one level of rows
// at its pitch, CONTROL1 bits 31:16. A compressed texture stores each level as rows of 4x4 blocks,
// not swizzled.
struct texture_layout {
    u32 color{}, width{}, height{}, levels{1}, faces{1}, pitch{}, texel{}, block{};
    // A volume, SET_TEXTURE_FORMAT's dimensionality 3, swizzled: depth slices, 2^BASE_SIZE_P, each
    // level halving it as it does the width and height.
    u32 depth{1};
    // A cube map with a border of its own (BORDER_SOURCE, FORMAT bit 3, clear): width and height are what memory
    // stores, at least 16 and twice the texture's, which lies 4 texels in from each side, inner_width by
    // inner_height; the texels around it are the border its edges filter with, one's width of them read.
    u32 inner_width{}, inner_height{};
    bool linear{}, cube{}, volume{}, border{};
    size_t face_bytes{};
    size_t level_bytes(u32 level) const;
};
texture_layout layout_of(const graphics::tex_stage_t &stage);
// FILTER's LOD bias (bits 12:0), signed, in 1/256 level.
inline i32 lod_bias_of(const graphics::tex_stage_t &stage) {
    return static_cast<i32>((stage.filter & 0x1fff) ^ 0x1000) - 0x1000;
}

// An I8 texture 0Bh looks its indices up in palette, entries A8R8G8B8. The compressed formats
// decode their 4x4 blocks as S3TC defines them.
bool decode_texels(u32 color, bool linear, u32 pitch, const u8 *source, u32 width, u32 height, const u8 *palette,
                   u32 palette_entries, u8 *out);
// The 16-bit words in a texel of Y16 (32h swizzled, 35h linear: 1) or YB16_YA16 (33h, 36h: 2, YA the lower); 0 for others.
// The card filters them whole and shows their bytes: Y16's high one in green, its low one in blue, red and alpha full;
// YA's in green and blue, YB's in alpha and red.
u32 texture_words(u32 color);
// Such a texture as its words, in rows: width * height * words of them at out.
bool decode_words(u32 words, bool linear, u32 pitch, const u8 *source, u32 width, u32 height, u8 *out);
// A compressed volume keeps its 4x4 blocks four slices deep: for each group of four slices, each
// block position's blocks of the group's slices in turn.
bool decode_volume_texels(u32 color, const u8 *source, u32 width, u32 height, u32 depth, const u8 *palette,
                          u32 palette_entries, u8 *out);
}
