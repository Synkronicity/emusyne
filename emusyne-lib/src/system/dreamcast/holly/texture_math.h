#pragma once
#include "helpers/int.h"
namespace DREAMCAST::HOLLY {
// DC twiddled texel index in a w*h texture; the min dimension is bit-interleaved, any excess in
// the larger dimension is laid out as linear square blocks
static inline u32 twiddle(u32 x, u32 y, u32 w, u32 h) {
    u32 square = w < h ? w : h;
    u32 index = 0, bit = 0;
    for (u32 m = 1; m < square; m <<= 1, bit++) {
        index |= ((y >> bit) & 1) << (2 * bit);
        index |= ((x >> bit) & 1) << (2 * bit + 1);
    }
    if (w > h) index += (x & ~(square - 1)) * h;
    else if (h > w) index += (y & ~(square - 1)) * w;
    return index;
}

// Mipmapped textures store the chain smallest->largest; the TCW base points at the 1x1 level, so we
// skip to the full-size level. idx = log2 = tex_u_size + 3. VQMipPoint includes the 2KB
// codebook; OtherMipPoint is in texels.
static constexpr u32 VQ_CODEBOOK_SIZE = 2048;
static constexpr u32 OtherMipPoint[11] = {0x3, 0x4, 0x8, 0x18, 0x58, 0x158, 0x558, 0x1558, 0x5558, 0x15558, 0x55558};
static constexpr u32 VQMipPoint[11] = {
    VQ_CODEBOOK_SIZE + 0x0, VQ_CODEBOOK_SIZE + 0x1, VQ_CODEBOOK_SIZE + 0x2, VQ_CODEBOOK_SIZE + 0x6,
    VQ_CODEBOOK_SIZE + 0x16, VQ_CODEBOOK_SIZE + 0x56, VQ_CODEBOOK_SIZE + 0x156, VQ_CODEBOOK_SIZE + 0x556,
    VQ_CODEBOOK_SIZE + 0x1556, VQ_CODEBOOK_SIZE + 0x5556, VQ_CODEBOOK_SIZE + 0x15556};

// DC YUV422 -> RGB: Y,U,V in 0..255 -> r,g,b in 0..255. U,V are biased at 128.
static inline void yuv_to_rgb(f32 Y, f32 U, f32 V, f32 &r, f32 &g, f32 &b) {
    f32 u = U - 128.0f, v = V - 128.0f;
    r = Y + 1.375f * v;
    g = Y - 0.34375f * u - 0.6875f * v;
    b = Y + 1.71875f * u;
    r = r < 0 ? 0 : (r > 255 ? 255 : r);
    g = g < 0 ? 0 : (g > 255 ? 255 : g);
    b = b < 0 ? 0 : (b > 255 ? 255 : b);
}

}
