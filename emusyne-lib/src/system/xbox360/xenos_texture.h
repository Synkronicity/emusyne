#pragma once
// Xenos's block-compressed textures (DXT1, DXT2/3, DXT4/5): their size in memory and their texels.
// A texture of these formats is a grid of 4x4 texel blocks, 8 bytes each (DXT1) or 16 (the rest),
// laid out as a surface whose elements are blocks: tiled by block (xenos_tiling.h, the block's size
// as the element's) or in rows of pitch/4 blocks. Each 32-bit word of a block is swapped by the
// fetch constant's endian mode first; the block is then the S3TC block every DXT decoder reads
// (EXT_texture_compression_s3tc, the D3D formats of the same names).
#include <cstddef>

#include "helpers/int.h"

namespace XBOX360::XENOS {

// Texture formats (Xenia's TextureFormat numbering).
constexpr u32 TF_8 = 2, TF_8_8_8_8 = 6, TF_DXT1 = 0x12, TF_DXT2_3 = 0x13, TF_DXT4_5 = 0x14, TF_32_FLOAT = 36;

[[nodiscard]] constexpr bool texture_compressed(u32 format) { return format >= TF_DXT1 && format <= TF_DXT4_5; }
// A compressed format's block size, log2 bytes.
[[nodiscard]] constexpr u32 block_bytes_log2(u32 format) { return format == TF_DXT1 ? 3 : 4; }

// The bytes a compressed texture's base level spans from its address: `pitch` and `height` in texels.
u32 compressed_bytes(u32 format, u32 pitch, u32 height, bool tiled);

// The base level decoded to `width` x `height` texels of RGBA8 (red in the low byte), from `size`
// bytes at `bytes`. Blocks beyond `size` decode as zero. DXT1's blocks with colour 0 not above
// colour 1 have three colours and transparent black; DXT2/3's and DXT4/5's colour blocks always
// have four. DXT2 and DXT4 (alpha premultiplied) decode as DXT3 and DXT5: the shader sees the
// same texels.
void decode_compressed(u32 format, const u8 *bytes, size_t size, u32 pitch, u32 width, u32 height, u32 endian, bool tiled,
                       u32 *out);

} // namespace XBOX360::XENOS
