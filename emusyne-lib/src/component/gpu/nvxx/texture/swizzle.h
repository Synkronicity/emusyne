#pragma once
#include "helpers/int.h"

#include <cstring>
#include <vector>

namespace NVxx {
// Swizzled surfaces and textures interleave a texel's coordinate bits, x's first, the longer
// side's remaining bits on top.
struct swizzle_masks {
    u32 x{}, y{};
};
constexpr swizzle_masks swizzle_for(u32 width, u32 height) {
    swizzle_masks masks{};
    for (u32 bit = 1, address = 1; bit < width || bit < height; bit <<= 1) {
        if (bit < width) {
            masks.x |= address;
            address <<= 1;
        }
        if (bit < height) {
            masks.y |= address;
            address <<= 1;
        }
    }
    return masks;
}

constexpr u32 deposit(u32 value, u32 mask) {
    u32 out = 0;
    for (u32 bit = 1; mask; bit <<= 1, mask &= mask - 1)
        if (value & bit) out |= mask & (0u - mask);
    return out;
}

constexpr u32 swizzled_index(const swizzle_masks &masks, u32 x, u32 y) {
    return deposit(x, masks.x) | deposit(y, masks.y);
}

inline void unswizzle(const u8 *source, u32 width, u32 height, u32 bpp, std::vector<u8> &out) {
    out.resize(static_cast<size_t>(width) * height * bpp);
    const swizzle_masks masks = swizzle_for(width, height);
    u32 oy = 0;
    for (u32 y = 0; y < height; ++y) {
        u32 ox = 0;
        for (u32 x = 0; x < width; ++x) {
            std::memcpy(out.data() + (static_cast<size_t>(y) * width + x) * bpp, source + static_cast<size_t>(oy + ox) * bpp, bpp);
            ox = (ox - masks.x) & masks.x;
        }
        oy = (oy - masks.y) & masks.y;
    }
}

// A swizzled volume interleaves its z bits too, after x's and y's at each bit.
inline void unswizzle_volume(const u8 *source, u32 width, u32 height, u32 depth, u32 bpp, std::vector<u8> &out) {
    u32 mx = 0, my = 0, mz = 0;
    for (u32 bit = 1, address = 1; bit < width || bit < height || bit < depth; bit <<= 1) {
        if (bit < width) {
            mx |= address;
            address <<= 1;
        }
        if (bit < height) {
            my |= address;
            address <<= 1;
        }
        if (bit < depth) {
            mz |= address;
            address <<= 1;
        }
    }
    out.resize(static_cast<size_t>(width) * height * depth * bpp);
    u8 *to = out.data();
    for (u32 z = 0, oz = 0; z < depth; ++z, oz = (oz - mz) & mz)
        for (u32 y = 0, oy = 0; y < height; ++y, oy = (oy - my) & my)
            for (u32 x = 0, ox = 0; x < width; ++x, ox = (ox - mx) & mx, to += bpp)
                std::memcpy(to, source + static_cast<size_t>(oz | oy | ox) * bpp, bpp);
}

inline void unswizzle_rect(const u8 *source, const swizzle_masks &masks, u32 width, u32 height, u32 bpp, u8 *rows,
                           size_t row_bytes) {
    for (u32 y = 0, oy = 0; y < height; ++y, oy = (oy - masks.y) & masks.y)
        for (u32 x = 0, ox = 0; x < width; ++x, ox = (ox - masks.x) & masks.x)
            std::memcpy(rows + y * row_bytes + static_cast<size_t>(x) * bpp, source + static_cast<size_t>(oy | ox) * bpp, bpp);
}

inline void swizzle_rect(const u8 *rows, size_t row_bytes, u32 width, u32 height, u32 bpp, const swizzle_masks &masks,
                         u8 *out) {
    for (u32 y = 0, oy = 0; y < height; ++y, oy = (oy - masks.y) & masks.y)
        for (u32 x = 0, ox = 0; x < width; ++x, ox = (ox - masks.x) & masks.x)
            std::memcpy(out + static_cast<size_t>(oy | ox) * bpp, rows + y * row_bytes + static_cast<size_t>(x) * bpp, bpp);
}
}
