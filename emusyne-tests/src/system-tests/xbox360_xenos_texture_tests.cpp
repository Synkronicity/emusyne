// Xenos's DXT textures (system/xbox360/xenos_texture.h) decoded from blocks built here, each texel
// known: DXT1's four-colour and three-colour blocks, DXT3's explicit alpha, DXT5's eight- and
// six-alpha blocks, every endian mode, and a tiled texture whose blocks each carry their own
// colour (so a block decoded from the wrong place shows).
#include <bit>
#include <cstdio>
#include <cstring>
#include <vector>

#include "system/xbox360/xenos_texture.h"
#include "system/xbox360/xenos_tiling.h"

using namespace XBOX360::XENOS;

namespace {

int failures = 0;
void check(bool ok, const char *what) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

u32 swap_word(u32 v, u32 mode) {
    switch (mode & 3) {
        case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
        case 2: return std::byteswap(v);
        case 3: return (v << 16) | (v >> 16);
        default: return v;
    }
}

// A block's words as the decoder sees them after the swap, stored as memory holds them.
void put_block(std::vector<u8> &mem, size_t at, const u32 *words, u32 count, u32 endian) {
    for (u32 i = 0; i < count; ++i) {
        const u32 raw = swap_word(words[i], endian); // each mode's swap is its own inverse
        std::memcpy(mem.data() + at + 4 * i, &raw, 4);
    }
}

u32 rgba(u32 r, u32 g, u32 b, u32 a) { return r | (g << 8) | (b << 16) | (a << 24); }

void dxt1_four_colours(u32 endian) {
    // Red and blue; indices 0, 1, 2, 3 along each row.
    const u32 words[2] = {0xF800u | (0x001Fu << 16), 0xE4E4E4E4u};
    std::vector<u8> mem(8);
    put_block(mem, 0, words, 2, endian);
    u32 out[16];
    decode_compressed(TF_DXT1, mem.data(), mem.size(), 4, 4, 4, endian, false, out);
    char what[80];
    std::snprintf(what, sizeof what, "DXT1 four colours, endian %u", endian);
    check(out[0] == rgba(255, 0, 0, 255) && out[1] == rgba(0, 0, 255, 255) && out[2] == rgba(170, 0, 85, 255) &&
              out[3] == rgba(85, 0, 170, 255) && out[12] == out[0] && out[15] == out[3],
          what);
}

void dxt1_three_colours() {
    // Colour 0 below colour 1: index 2 the mean, 3 transparent black.
    const u32 words[2] = {0x001Fu | (0xF800u << 16), 0xE4E4E4E4u};
    std::vector<u8> mem(8);
    put_block(mem, 0, words, 2, 1);
    u32 out[16];
    decode_compressed(TF_DXT1, mem.data(), mem.size(), 4, 4, 4, 1, false, out);
    check(out[0] == rgba(0, 0, 255, 255) && out[1] == rgba(255, 0, 0, 255) && out[2] == rgba(128, 0, 128, 255) && out[3] == 0,
          "DXT1 three colours and transparent black");
}

void dxt3_alpha() {
    // Alpha nibbles 0..15 in texel order; colour white, index 0 everywhere.
    const u32 words[4] = {0x76543210u, 0xFEDCBA98u, 0xFFFFu | (0x0000u << 16), 0};
    std::vector<u8> mem(16);
    put_block(mem, 0, words, 4, 2);
    u32 out[16];
    decode_compressed(TF_DXT2_3, mem.data(), mem.size(), 4, 4, 4, 2, false, out);
    bool ok = true;
    for (u32 t = 0; t < 16; ++t) ok = ok && out[t] == rgba(255, 255, 255, t * 17);
    check(ok, "DXT3 explicit alpha");
}

void dxt5_alpha() {
    // Eight alphas (255 > 0): texel t takes index t % 8. Then six (0 < 255): 0, 255, four between, 0, 255.
    for (const bool eight : {true, false}) {
        const u32 a0 = eight ? 255 : 0, a1 = eight ? 0 : 255;
        u64 bits = 0;
        for (u32 t = 0; t < 16; ++t) bits |= u64{t % 8} << (3 * t);
        const u32 words[4] = {a0 | (a1 << 8) | static_cast<u32>((bits & 0xffff) << 16), static_cast<u32>(bits >> 16), 0xFFFFu, 0};
        std::vector<u8> mem(16);
        put_block(mem, 0, words, 4, 1);
        u32 out[16];
        decode_compressed(TF_DXT4_5, mem.data(), mem.size(), 4, 4, 4, 1, false, out);
        const u32 expect8[8] = {255, 0, 219, 182, 146, 109, 73, 36};
        const u32 expect6[8] = {0, 255, 51, 102, 153, 204, 0, 255};
        bool ok = true;
        for (u32 t = 0; t < 16; ++t) ok = ok && out[t] == rgba(255, 255, 255, (eight ? expect8 : expect6)[t % 8]);
        check(ok, eight ? "DXT5 eight alphas" : "DXT5 six alphas, 0 and 255");
    }
}

void tiled_and_linear_places() {
    // 64x40 texels (16x10 blocks), pitch 64: block (bx, by) solid in colour index 0, its colour
    // 5:6:5 (bx, by, 7). Its texels must come back at its own place, tiled or not; the texture's
    // last row of blocks cut to its height.
    const u32 width = 64, height = 38, pitch = 64, wide = 16, high = 10;
    for (const bool tiled : {false, true}) {
        std::vector<u8> mem(compressed_bytes(TF_DXT1, pitch, height, tiled));
        for (u32 by = 0; by < high; ++by)
            for (u32 bx = 0; bx < wide; ++bx) {
                const u32 colour = (bx << 11) | (by << 5) | 7;
                const u32 words[2] = {colour | (0u << 16), 0};
                const u32 index = tiled ? tiled_offset_2d(bx, by, wide, 3) : by * wide + bx;
                put_block(mem, size_t{index} * 8, words, 2, 1);
            }
        std::vector<u32> out(width * height);
        decode_compressed(TF_DXT1, mem.data(), mem.size(), pitch, width, height, 1, tiled, out.data());
        bool ok = true;
        for (u32 y = 0; y < height; ++y)
            for (u32 x = 0; x < width; ++x) {
                const u32 r = x / 4, g = y / 4;
                ok = ok && out[y * width + x] == rgba((r << 3) | (r >> 2), (g << 2) | (g >> 4), (7 << 3) | (7 >> 2), 255);
            }
        check(ok, tiled ? "a tiled DXT1 texture's blocks in place" : "a linear DXT1 texture's blocks in place");
    }
}

} // namespace

int main() {
    for (u32 endian = 0; endian < 4; ++endian) dxt1_four_colours(endian);
    dxt1_three_colours();
    dxt3_alpha();
    dxt5_alpha();
    tiled_and_linear_places();
    if (failures) {
        std::printf("xbox360 Xenos texture tests: %d failed\n", failures);
        return 1;
    }
    std::printf("xbox360 Xenos texture tests: all passed\n");
    return 0;
}
