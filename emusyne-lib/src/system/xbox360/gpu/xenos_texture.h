#pragma once
// Xenos's block-compressed textures (DXT1, DXT2/3, DXT4/5): their size in memory and their texels.
// A texture of these formats is a grid of 4x4 texel blocks, 8 bytes each (DXT1) or 16 (the rest),
// laid out as a surface whose elements are blocks: tiled by block (xenos_tiling.h, the block's size
// as the element's) or in rows of pitch/4 blocks. Each 32-bit word of a block is swapped by the
// fetch constant's endian mode first; the block is then the S3TC block every DXT decoder reads
// (EXT_texture_compression_s3tc, the D3D formats of the same names).
#include <cstddef>
#include <vector>

#include "helpers/int.h"

namespace XBOX360::XENOS {

// Texture formats (Xenia's TextureFormat numbering).
constexpr u32 TF_8_8_8_8_AS_16_16_16_16 = 0x32, TF_DXT1_AS_16_16_16_16 = 0x33, TF_DXT2_3_AS_16_16_16_16 = 0x34, TF_DXT4_5_AS_16_16_16_16 = 0x35;
constexpr u32 TF_10_11_11 = 16, TF_11_11_10 = 17, TF_10_11_11_AS_16_16_16_16 = 55, TF_11_11_10_AS_16_16_16_16 = 56;
constexpr u32 TF_8 = 2, TF_1_5_5_5 = 3, TF_5_6_5 = 4, TF_6_5_5 = 5, TF_4_4_4_4 = 15, TF_8_8_8_8 = 6, TF_8_8 = 10, TF_2_10_10_10 = 7, TF_DXT1 = 0x12, TF_DXT2_3 = 0x13, TF_DXT4_5 = 0x14, TF_24_8 = 22, TF_24_8_FLOAT = 23,
              TF_16 = 24, TF_16_16 = 25, TF_16_16_16_16 = 26, TF_16_EXPAND = 27, TF_16_16_EXPAND = 28, TF_16_16_16_16_EXPAND = 29, TF_16_FLOAT = 30, TF_16_16_FLOAT = 31, TF_16_16_16_16_FLOAT = 32, TF_32_FLOAT = 36, TF_32_32_FLOAT = 37, TF_32_32_32_32_FLOAT = 38,
              TF_DXN = 0x31, TF_2_10_10_10_AS_16_16_16_16 = 0x36, TF_DXT3A = 0x3a, TF_DXT5A = 0x3b, TF_CTX1 = 0x3c;

// The float formats uploaded as their own bits (each 32-bit word after the constant's swap) in the
// host's format of the same layout: 16:16 and 16:16:16:16 halves, 32:32 and 32:32:32:32 floats.
// The _EXPAND formats' texels are halves too (the texture unit widens them to 32-bit floats; Xenia
// gives them the half-float host formats): as 16:16 and 16:16:16:16 float.
[[nodiscard]] constexpr bool texture_half_expand(u32 format) {
    return format == TF_16_EXPAND || format == TF_16_16_EXPAND || format == TF_16_16_16_16_EXPAND;
}
// One half a texel (16-bit float and 16 _EXPAND): widened to one 32-bit float on the host.
[[nodiscard]] constexpr bool texture_half_single(u32 format) { return format == TF_16_FLOAT || format == TF_16_EXPAND; }
[[nodiscard]] constexpr bool texture_float_vector(u32 format) {
    return format == TF_16_FLOAT || format == TF_16_16_FLOAT || format == TF_16_16_16_16_FLOAT || format == TF_32_32_FLOAT ||
           format == TF_32_32_32_32_FLOAT || texture_half_expand(format);
}
// 16:16 and 16:16:16:16, normalised: decoded to 32-bit floats by each component's sign (the fetch
// constant's dword 0 bits 2-9: unsigned, signed, biased, gamma) and its exponent adjust (dword 3
// bits 13-18, signed: times 2^n).
[[nodiscard]] constexpr bool texture_normalised16(u32 format) { return format == TF_16 || format == TF_16_16 || format == TF_16_16_16_16; }
// 2:10:10:10 (x in bits 0-9, y 10-19, z 20-29, w 30-31), and the same texels sampled as
// 16:16:16:16 (format 54: the filtering's precision, not the layout, differs): decoded to 32-bit
// floats by sign and exponent adjust as the 16-bit normalised formats.
[[nodiscard]] constexpr bool texture_packed_2_10_10_10(u32 format) { return format == TF_2_10_10_10 || format == TF_2_10_10_10_AS_16_16_16_16; }
// 10:11:11 (x 11 bits from bit 0, y 11, z 10; Xenia's R11G11B10) and 11:11:10 (x 10, y 11, z 11),
// and each sampled as 16:16:16:16 (55, 56; BioShock 2's): w 1.
[[nodiscard]] constexpr bool texture_packed_11(u32 format) {
    return format == TF_10_11_11 || format == TF_11_11_10 || format == TF_10_11_11_AS_16_16_16_16 || format == TF_11_11_10_AS_16_16_16_16;
}
// The 32-bit packed formats decoded by component (x from bit 0 up), and component k's bits (0: w 1).
[[nodiscard]] constexpr bool texture_packed_word(u32 format) { return texture_packed_2_10_10_10(format) || texture_packed_11(format); }
[[nodiscard]] constexpr u32 packed_word_bits(u32 format, u32 k) {
    if (texture_packed_2_10_10_10(format)) return k == 3 ? 2 : 10;
    if (format == TF_10_11_11 || format == TF_10_11_11_AS_16_16_16_16) return k == 3 ? 0 : k == 2 ? 10 : 11;
    return k == 3 ? 0 : k == 0 ? 10 : 11;
}
// The formats decoded to floats by their components' signs, the exponent adjust and the number
// format (dword 3 bit 0: integer, the stored values unscaled).
[[nodiscard]] constexpr bool texture_normalised(u32 format) { return texture_normalised16(format) || texture_packed_word(format); }
// The 16-bit packed formats, each component unsigned normalised from bit 0 up (Xenia's notes on
// the layouts: 1:5:5:5 is R5 G5 B5 A1, 5:6:5 R5 G6 B5, 6:5:5 R5 G5 B6, 4:4:4:4 R4 G4 B4 A4); the
// renderer widens them to 8:8:8:8 (the two without alpha reading blue there, as Xenia's swizzles).
[[nodiscard]] constexpr bool texture_packed16(u32 format) {
    return format == TF_1_5_5_5 || format == TF_5_6_5 || format == TF_6_5_5 || format == TF_4_4_4_4;
}
// An uncompressed texel's size, log2 bytes.
[[nodiscard]] constexpr u32 texel_bytes_log2(u32 format) {
    return format == TF_8                                                                          ? 0
           : format == TF_8_8 || format == TF_16 || format == TF_16_FLOAT || format == TF_16_EXPAND || texture_packed16(format) ? 1
           : format == TF_16_16_16_16_FLOAT || format == TF_16_16_16_16_EXPAND || format == TF_32_32_FLOAT || format == TF_16_16_16_16 ? 3
           : format == TF_32_32_32_32_FLOAT                                                        ? 4
                                                                                                   : 2;
}
// What a texture's decode reads from its fetch constant beyond the layout: a normalised
// format's signs and exponent adjust (part of its cache key: the same bytes decode differently).
// A 2:10:10:10 texture's, unsigned and normalised: the host has the format, its word the chip's; four bytes a texel, not the sixteen of
// the floats a signed one needs, and the exponent adjust is the shader's.
[[nodiscard]] constexpr bool texture_ten_words(const u32 *fetch) {
    return texture_packed_2_10_10_10(fetch[1] & 0x3f) && !((fetch[0] >> 2) & 0xff) && !(fetch[3] & 1);
}
// A normalised 16:16:16:16 one's, its four components all unsigned (1) or all signed (2): the same, on a host that filters those
// formats (else floats as before, but for the exponent adjust). 0: another, signs and exponent decoded.
[[nodiscard]] constexpr u32 texture_sixteen_words(const u32 *fetch) {
    const u32 signs = (fetch[0] >> 2) & 0xff;
    return (fetch[1] & 0x3f) != TF_16_16_16_16 || (fetch[3] & 1) ? 0 : !signs ? 1 : signs == 0x55 ? 2 : 0;
}
// A texture of 8-bit components (8, 8:8, 8:8:8:8, DXN, DXT5A) whose fetch reads every one of them as signed, normalised: held as
// signed texels, so that what a filter blends is the signed values. Blended as unsigned and given their sign after, -1 (255) and
// 1 came to about 128, the most negative there is: specks and contour lines over Hydro Thunder Hurricane's water, whose ripples
// are such a texture. Not one of which some components are signed and some not.
[[nodiscard]] constexpr bool texture_signed_bytes(const u32 *fetch) {
    const u32 format = fetch[1] & 0x3f;
    if ((fetch[3] & 1) || !(format == TF_8 || format == TF_8_8 || format == TF_8_8_8_8 || format == TF_DXN || format == TF_DXT5A)) return false;
    bool any = false;
    for (u32 i = 0; i < 4; ++i) {
        const u32 from = (fetch[3] >> (1 + 3 * i)) & 7; // the swizzle: 0-3 a component, else a constant
        if (from > 3) continue;
        if (((fetch[0] >> (2 + 2 * from)) & 3) != 1) return false;
        any = true;
    }
    return any;
}
[[nodiscard]] constexpr u64 texture_decode_bits(const u32 *fetch) {
    if (texture_signed_bytes(fetch)) return 1;
    if (texture_sixteen_words(fetch)) return (fetch[0] >> 2) & 0xff;
    return !texture_ten_words(fetch) && texture_normalised(fetch[1] & 0x3f) ? u64{(fetch[0] >> 2) & 0xff} | u64{(fetch[3] >> 13) & 0x3f} << 8 | u64{fetch[3] & 1} << 14 : 0;
}

// A depth target's words read as a texture (24:8: depth in bits 8-31, stencil 0-7): the depth, 24-bit
// unsigned normalised or (24:8 float) 20e4, as one red float a texel. The stencil is not read.
[[nodiscard]] constexpr bool texture_depth(u32 format) { return format == TF_24_8 || format == TF_24_8_FLOAT; }
// A format whose texels are another's by another name (Xenia's k_8_A 8, k_8_B 9 and k_8_8_8_8_A 14; inferred from the names), as that
// one; any other as it is.
[[nodiscard]] constexpr u32 texture_plain_format(u32 format) { return format == 8 || format == 9 ? TF_8 : format == 14 ? TF_8_8_8_8 : format; }
// The formats uploaded as one 32-bit float a texel (red; green and blue 0, alpha 1).
[[nodiscard]] constexpr bool texture_float_texels(u32 format) { return format == TF_32_FLOAT || texture_depth(format); }

// A texture the renderer decodes on the GPU from its copy of a pending resolve's destination
// (xenos_untile.comp's kinds, into the CPU decode's layout for the format), or -1: 8:8:8:8 and
// 32-bit float (the word as it is), 24:8 and 24:8 float, the 16-bit normalised formats, the float
// vectors, 2:10:10:10.
[[nodiscard]] constexpr int texture_gpu_kind(u32 format) {
    return format == TF_8_8_8_8 || format == TF_32_FLOAT  ? 0
           : format == TF_24_8                            ? 1
           : format == TF_24_8_FLOAT                      ? 2
           : texture_normalised16(format)                 ? 3
           : texture_float_vector(format)                 ? 4
           : texture_packed_2_10_10_10(format)            ? 5
           : format == TF_10_11_11 || format == TF_10_11_11_AS_16_16_16_16 ? 6
           : texture_packed_11(format)                    ? 7
           : format == TF_8_8_8_8_AS_16_16_16_16          ? 8
           : format == TF_4_4_4_4                         ? 10
           : format == TF_1_5_5_5                         ? 11
           : format == TF_5_6_5                           ? 12
           : format == TF_6_5_5                           ? 13
           : format == TF_8                               ? 14
           : format == TF_8_8                             ? 15
                                                          : -1;
}

// The "as 16:16:16:16" formats (Xenia's TextureFormat 0x32-0x35): 8:8:8:8, DXT1, DXT2/3 and DXT4/5
// laid out as those, filtered at 16 bits a component. The renderer decodes them to 16-bit unsigned
// normalised texels (8:8:8:8's bytes exactly, the DXT palettes computed at 16 bits) and filters
// those. Their base formats' layout:
[[nodiscard]] constexpr bool texture_as16(u32 format) { return format >= TF_8_8_8_8_AS_16_16_16_16 && format <= TF_DXT4_5_AS_16_16_16_16; }
[[nodiscard]] constexpr u32 as16_base(u32 format) {
    return format == TF_8_8_8_8_AS_16_16_16_16 ? TF_8_8_8_8 : texture_as16(format) ? TF_DXT1 + (format - TF_DXT1_AS_16_16_16_16) : format;
}
// The block-compressed formats: DXT1, DXT2/3, DXT4/5 (and each "as 16:16:16:16"); DXN (two DXT5 alpha
// blocks: red, then green, as BC5); DXT3A (4-bit values) and DXT5A (a DXT5 alpha block, as BC4), one
// channel each.
[[nodiscard]] constexpr bool texture_compressed(u32 format) {
    format = as16_base(format);
    return (format >= TF_DXT1 && format <= TF_DXT4_5) || format == TF_DXN || format == TF_DXT3A || format == TF_DXT5A || format == TF_CTX1;
}
// A compressed format's block size, log2 bytes.
[[nodiscard]] constexpr u32 block_bytes_log2(u32 format) {
    format = as16_base(format);
    return format == TF_DXT1 || format == TF_DXT3A || format == TF_DXT5A || format == TF_CTX1 ? 3 : 4;
}

// A texture of a packed 16-bit format (texture_packed16) decoded to RGBA8 (red in the low byte), from `size` bytes at `bytes`:
// each component widened to 8 bits by repeating its high bits; 5:6:5 and 6:5:5 read blue as alpha. `pitch` in texels. Those
// beyond `size` decode as zero words.
void decode_packed16(u32 format, const u8 *bytes, size_t size, u32 pitch, u32 width, u32 height, u32 endian, bool tiled, u32 *out);
// The BC format (BC1 to BC5) a compressed one's blocks are, once untiled and swapped, texel for texel as decode_compressed's: red
// alone (DXT5A) and red and green (DXN) with 0 for the rest and alpha 1. 0: none (DXT3A, CTX1), or not at the chip's precision (the
// "as 16:16:16:16" ones, filtered at 16 bits).
[[nodiscard]] constexpr u32 texture_bc(u32 format) {
    return format == TF_DXT1 ? 1 : format == TF_DXT2_3 ? 2 : format == TF_DXT4_5 ? 3 : format == TF_DXT5A ? 4 : format == TF_DXN ? 5 : 0;
}
// The bytes a texel takes in the renderer's image of a texture decoded from RAM: 8 and 8:8 as they are (R8, R8G8), "as 16:16:16:16"
// 16 bits a component, the 16-bit normalised formats' floats twice the source, 2:10:10:10's and 10:11:11's four floats, else 4.
[[nodiscard]] constexpr u32 host_texel_bytes(u32 format) {
    return format == TF_8 ? 1 : format == TF_8_8 ? 2 : texture_as16(format) ? 8 : texture_half_single(format) ? 4
           : texture_float_vector(format) ? 1u << texel_bytes_log2(format)
           : texture_normalised16(format) ? 2u << texel_bytes_log2(format)
           : texture_packed_word(format)  ? 16
                                          : 4;
}
[[nodiscard]] constexpr u32 host_texel_bytes(const u32 *fetch) {
    return texture_ten_words(fetch) ? 4 : texture_sixteen_words(fetch) ? 8 : host_texel_bytes(fetch[1] & 0x3f);
}

// The bytes a compressed texture's base level spans from its address: `pitch` and `height` in texels.
u32 compressed_bytes(u32 format, u32 pitch, u32 height, bool tiled);

// The base level decoded to `width` x `height` texels of RGBA8 (red in the low byte), from `size`
// bytes at `bytes`. Blocks beyond `size` decode as zero. DXT1's blocks with colour 0 not above
// colour 1 have three colours and transparent black; DXT2/3's and DXT4/5's colour blocks always
// have four. DXT2 and DXT4 (alpha premultiplied) decode as DXT3 and DXT5: the shader sees the
// same texels.
// `as_signed` (DXN, DXT5A): the endpoints signed bytes, and so the texels (texture_signed_bytes).
void decode_compressed(u32 format, const u8 *bytes, size_t size, u32 pitch, u32 width, u32 height, u32 endian, bool tiled,
                       u32 *out, bool as_signed = false);
// The same at 16 bits a component (RGBA16, red in the low half): the endpoints widened exactly and
// the palette's steps computed at 16 bits ("as 16:16:16:16" DXT).
void decode_compressed16(u32 format, const u8 *bytes, size_t size, u32 pitch, u32 width, u32 height, u32 endian, bool tiled,
                         u64 *out);

// The bytes one 2D surface of the base level spans (a 2D texture, or one face of a cube map), for
// the formats the draws take (8, 8:8:8:8, 32-bit float, DXT).
u32 surface_bytes(u32 format, u32 pitch, u32 height, bool tiled);
// A 2D texture's mip levels after the base, those stored on their own from the fetch constant's
// mip address (dword 5 bits 12-31), not in the packed tail (Xenia's texture_util notes,
// documentation only): level L's rows as a texture whose base is the next power of two of the
// base's size would have them (that size >> L, at least 1), in blocks rounded up to 32 each way,
// a linear one's rows to 256 bytes, each level's from a 4 KB boundary after the one before; its
// texels the base's size >> L (at least 1). With packed mips (dword 5 bit 11), the levels from
// log2(the smaller side, rounded up) - 4 on share one tail: not listed here.
struct mip_level {
    u32 offset{};  // from the mip address
    u32 pitch{};   // row pitch in texels, as the decoders take it
    u32 rows{};    // stored rows in texels
    u32 width{}, height{};
    u32 bytes{};   // to the next level
    u32 x{}, y{};  // its place in the stored surface, in texels (a packed tail's level; else 0)
};
// The packed mip tail (dword 5 bit 11): the levels whose smaller side (in texels) is 16 or less share
// one surface, each at a place of its own (Xenia's notes on the layout, texture_util's
// GetPackedMipOffset; documentation only). Level `level`'s place there in texels, for a 2D texture
// of `width` x `height`, rounded down to the format's block (`block`: 4 a compressed format's, else 1);
// false where the level is not in the tail (its smaller side over 16).
bool packed_place(u32 width, u32 height, u32 level, u32 block, u32 &x, u32 &y);
// The blocks of the `width` x `height` texels from (x, y) on (at a block's corner), untiled, their words swapped, row by row
// into `out` without gaps. Blocks beyond `size` are zero, as decode_compressed's.
void untile_blocks(u32 format, const u8 *bytes, size_t size, u32 pitch, u32 x, u32 y, u32 width, u32 height, u32 endian, bool tiled, u8 *out);
constexpr u32 MAX_MIP_LEVELS = 13;
// Levels 1 up to `max_level` (dword 4 bits 6-9), into `out` (level 1 first; those stored on their own,
// then a packed tail's after level 0, all at the tail's offset, each at its place); their count. A
// cube's or stacked texture's (`layers` of them): each level's layers one after another, `bytes`
// apart, then the next level (Xenia's notes on the layout: the level's slice stride times the array
// size).
u32 mip_levels(u32 format, u32 width, u32 height, bool tiled, bool packed, u32 max_level, mip_level *out, u32 layers = 1);

// Which of a texture's bytes its texels come from. A level smaller than its 32x32 tile leaves most of the tile unused (a 64x64
// DXT1 level a quarter of 8 KB filled), and a game keeps other data there: Rise of the Tomb Raider writes in its textures' gaps
// all the time, and each write had made the texture a new one, copied, decoded and uploaded again (680 a second, nine in ten
// of them with every texel as it was).
struct byte_range {
    u32 at{}, bytes{};
};
struct texel_map {
    std::vector<byte_range> base, mips; // in order, none touching the next; empty: the region counts whole
    u32 mips_from{};                    // `mips` are from here in the mip area; the bytes before it count whole
    u64 salt{};                         // its shape's own (for the keys made by it)
};
constexpr u32 TEXEL_MAP_LIMIT = 128 * 1024; // the largest region given by ranges
// A texture's: `bytes` at its base (its faces or layers `faces`, each `gap` from the last, the base's texels from (base_x, base_y)
// of each), its `count` levels in `levels` as mip_levels gives them and `mip_bytes` of them all.
texel_map map_texels(u32 format, u32 pitch, u32 width, u32 height, u32 base_x, u32 base_y, bool tiled, u32 faces, u32 gap, u32 bytes,
                     const mip_level *levels, u32 count, u32 mip_bytes);

// A cube map's faces follow each other, each from a 4 KB boundary (Xenia's subresource alignment,
// documentation only): face n at n times this from the texture's address.
[[nodiscard]] constexpr u32 face_stride(u32 surface) { return (surface + 0xfffu) & ~0xfffu; }
// The distance between a cube's faces or a stacked texture's layers: the surface with its rows of
// blocks rounded up to 32 (the tiles' height), a linear one's too, from a 4 KB boundary (Xenia's
// notes: strides count every padding; documentation only). Tomb Raider's 16x16 linear 8:8:8:8
// ambient cubes are 4 KB apart, their faces 8 KB apart (256-byte rows, 32 of them): two cubes'
// faces interleaved, which a 4 KB stride read half from the other cube.
u32 slice_stride(u32 format, u32 pitch, u32 height, bool tiled);
// The distance between a 3D texture's slices: a linear one's as a stacked texture's layers, its rows rounded up to 32. (Far Cry 3's
// ambient light: three 96x16x96 linear 8:8:8:8 volumes 0x188000 apart, 16 rows of each slice's 32 empty; read 16 rows apart, every
// other slice was the padding: too bright here, black there.) A tiled one's as 2D surfaces one after another, but for the 3D layout
// known (xenos_tiling.h tiled_offset_3d_32), which its readers apply.
u32 volume_stride(u32 format, u32 pitch, u32 height, bool tiled);

} // namespace XBOX360::XENOS
