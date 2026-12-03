#pragma once
#include "helpers/int.h"

// Xenos's tiled layout of 2D textures and resolve targets: where texel (x, y) of a surface `pitch`
// texels wide sits, in texels from its base. The layout is the one the XDK's XGAddress2DTiledOffset
// describes (published in its headers and in Xenia's texture_address.h, documentation only): 32x32
// macro tiles, each of 32x2 micro rows interleaved by bank and pipe. bytes_log2: the texel's size,
// 0 (1 byte) to 4 (16 bytes).
namespace XBOX360::XENOS {

constexpr u32 tiled_offset_2d(u32 x, u32 y, u32 pitch, u32 bytes_log2) {
    const u32 aligned = (pitch + 31) & ~31u;
    const u32 macro = ((x >> 5) + (y >> 5) * (aligned >> 5)) << (bytes_log2 + 7);
    const u32 micro = ((x & 7) + ((y & 6) << 2)) << bytes_log2;
    const u32 offset = macro + ((micro & ~15u) << 1) + (micro & 15) + ((y & 8) << (3 + bytes_log2)) + ((y & 1) << 4);
    return (((offset & ~511u) << 3) + ((offset & 448) << 2) + (offset & 63) + ((y & 16) << 7) +
            (((((y & 8) >> 2) + (x >> 3)) & 3) << 6)) >> bytes_log2;
}

// The bytes a tiled 2D surface spans: whole 32x32 macro tiles.
constexpr u32 tiled_bytes_2d(u32 pitch, u32 height, u32 bytes_log2) {
    return ((pitch + 31) & ~31u) * ((height + 31) & ~31u) << bytes_log2;
}

} // namespace XBOX360::XENOS
