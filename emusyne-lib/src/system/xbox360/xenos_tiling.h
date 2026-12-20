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

// The bytes a tiled 2D surface spans: whole 32x32 macro tiles, and at least to its last texel. With
// texels under four bytes a band's rows 16-31 lie 2 KB on (the layout's y bit 4), past the band's own
// bytes, its neighbour's in between: a 32x32 16-bit surface spans 3 KB, not 2. Its last texel: the
// layout's fields are disjoint bits, all at their largest at (pitch - 17, height - 1) of the aligned
// surface (checked against every texel for 8- to 128-bit texels, pitches 32-1280, heights 32-736).
// Rise of the Tomb Raider resolves its 32x32 16-bit log luminance there: sized at 2 KB, its rows 16-31
// were dropped, the texture read stale bytes there (NaN), and its exposure came out NaN: the menus
// washed out white.
constexpr u32 tiled_bytes_2d(u32 pitch, u32 height, u32 bytes_log2) {
    const u32 aligned = (pitch + 31) & ~31u, rows = (height + 31) & ~31u;
    const u32 whole = aligned * rows << bytes_log2;
    if (!aligned || !rows) return whole;
    const u32 last = (tiled_offset_2d(aligned - 17, rows - 1, aligned, bytes_log2) + 1) << bytes_log2;
    return whole > last ? whole : last;
}

// A tiled 3D texture's texel (x, y, z), in texels from its base, for 32-bit texels and slices up to
// 32x32 (aligned to 32x32): the one shape this is known for. Read off Far Cry 3's colour-grading LUT
// (32x32x32, 8:8:8:8), whose colours rise along their own axes: by this layout none of its 95,232
// neighbouring steps falls along its axis (by each slice read as a 2D tiled surface, 9,032 did, and
// the game's tone mapping came out banded white, cyan and magenta). Slices go in groups of four (16 KB
// each); in a group, 256-byte runs of 32 texels by two rows: the rows' half (y bit 4), then z bit 1,
// then y bit 3 crossed with the group's parity (z bit 2), z bit 0, y bits 1-2; in a run, 4x2 blocks,
// the x halves swapped by that same crossed bit; in a block, two rows of four.
constexpr u32 tiled_offset_3d_32(u32 x, u32 y, u32 z) {
    const u32 crossed = ((y >> 3) ^ (z >> 2)) & 1;
    const u32 run = ((y >> 4) & 1) * 32 + ((z >> 1) & 1) * 16 + crossed * 8 + (z & 1) * 4 + ((y >> 1) & 3);
    const u32 block = (((x >> 4) ^ crossed) & 1) * 4 + ((x >> 2) & 3);
    return (z >> 2) * 4096 + run * 64 + block * 8 + (y & 1) * 4 + (x & 3);
}

} // namespace XBOX360::XENOS
