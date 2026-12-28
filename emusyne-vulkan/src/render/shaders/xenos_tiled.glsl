// Where a texel lies in a tiled surface or volume (xenos_tiling.h's functions of these names), and the endian swap of a word:
// xenos_resolve.comp's, xenos_untile.comp's and xenos_words.comp's.
uint tiled_offset_2d(uint x, uint y, uint pitch, uint log2b) {
    const uint aligned = (pitch + 31u) & ~31u;
    const uint macro = ((x >> 5) + (y >> 5) * (aligned >> 5)) << (log2b + 7u);
    const uint micro = ((x & 7u) + ((y & 6u) << 2)) << log2b;
    const uint offset = macro + ((micro & ~15u) << 1) + (micro & 15u) + ((y & 8u) << (3u + log2b)) + ((y & 1u) << 4);
    return (((offset & ~511u) << 3) + ((offset & 448u) << 2) + (offset & 63u) + ((y & 16u) << 7) +
            (((((y & 8u) >> 2) + (x >> 3)) & 3u) << 6)) >> log2b;
}

// A tiled 3D texture's texel (32-bit texels, 32x32 slices), in texels from its base: xenos_tiling.h's
// tiled_offset_3d_32.
uint tiled_offset_3d_32(uint x, uint y, uint z) {
    const uint crossed = ((y >> 3) ^ (z >> 2)) & 1u;
    const uint run = ((y >> 4) & 1u) * 32u + ((z >> 1) & 1u) * 16u + crossed * 8u + (z & 1u) * 4u + ((y >> 1) & 3u);
    const uint block = (((x >> 4) ^ crossed) & 1u) * 4u + ((x >> 2) & 3u);
    return (z >> 2) * 4096u + run * 64u + block * 8u + (y & 1u) * 4u + (x & 3u);
}

// In two steps, the bytes of each half and then the halves: the four bytes turned in one expression came out with the low
// half left as it was from Intel's compiler on Windows (Far Cry 3's and Deus Ex: Human Revolution's pictures as noise).
uint swap_word(uint v, uint mode) {
    if (mode == 1u || mode == 2u) v = ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
    if (mode >= 2u) v = (v << 16) | (v >> 16);
    return v;
}
