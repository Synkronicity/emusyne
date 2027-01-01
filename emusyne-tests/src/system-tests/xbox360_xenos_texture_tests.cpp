// Xenos's DXT textures (system/xbox360/gpu/xenos_texture.h) decoded from blocks built here, each texel
// known: DXT1's four-colour and three-colour blocks, DXT3's explicit alpha, DXT5's eight- and
// six-alpha blocks, every endian mode, and a tiled texture whose blocks each carry their own
// colour (so a block decoded from the wrong place shows).
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

#include "system/xbox360/gpu/xenos_draw.h"
#include "system/xbox360/gpu/xenos_texture.h"
#include "system/xbox360/gpu/xenos_tiling.h"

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

// map_texels: a texture's levels decoded before and after every byte outside its ranges is changed are the same; and each range
// is needed: a block of it changed (the first, middle and last of each) shows in some level.
void texels_and_the_rest() {
    u32 seed = 777;
    const auto next = [&seed] { return seed = seed * 1664525u + 1013904223u; };
    struct shape { u32 format, pitch, width, height, faces; bool tiled, packed; };
    const shape shapes[] = {{TF_DXT1, 128, 128, 128, 1, true, true},  {TF_DXT1, 256, 256, 256, 1, true, true}, {TF_DXT4_5, 128, 128, 64, 1, true, true},
                            {TF_DXN, 256, 200, 120, 1, true, false},  {TF_DXT1, 64, 60, 33, 1, false, false},  {TF_DXT1, 32, 16, 16, 1, true, true},
                            {TF_DXT4_5, 64, 64, 64, 6, true, true},   {TF_DXT1, 1024, 1024, 1024, 1, true, true}, {TF_DXT3A, 512, 512, 256, 1, true, true}};
    for (const shape &t : shapes) {
        mip_level levels[MAX_MIP_LEVELS];
        const u32 count = mip_levels(t.format, t.width, t.height, t.tiled, t.packed, 15, levels, t.faces);
        const u32 mip_bytes = count ? levels[count - 1].offset + levels[count - 1].bytes * t.faces : 0;
        u32 bx = 0, by = 0;
        if (t.packed) packed_place(t.width, t.height, 0, 4, bx, by);
        const u32 face = surface_bytes(t.format, t.pitch, t.height + by, t.tiled), gap = slice_stride(t.format, t.pitch, t.height, t.tiled);
        const u32 bytes = (t.faces - 1) * gap + face;
        std::vector<u8> base(bytes), mips(mip_bytes);
        for (u8 &b : base) b = static_cast<u8>(next() >> 24);
        for (u8 &b : mips) b = static_cast<u8>(next() >> 24);
        const texel_map map = map_texels(t.format, t.pitch, t.width, t.height, bx, by, t.tiled, t.faces, gap, bytes, levels, count, mip_bytes);
        // Every texel of every face and level, by the decoder (an odd endian mode: words swapped).
        const auto seen = [&] {
            std::vector<u32> all;
            const auto add = [&](const u8 *from, size_t size, u32 pitch, u32 x, u32 y, u32 w, u32 h) {
                std::vector<u32> region(size_t{x + w} * (y + h));
                decode_compressed(t.format, from, size, pitch, x + w, y + h, 2, t.tiled, region.data());
                for (u32 r = 0; r < h; ++r) all.insert(all.end(), region.begin() + (y + r) * (x + w) + x, region.begin() + (y + r) * (x + w) + x + w);
            };
            for (u32 f = 0; f < t.faces; ++f) {
                add(base.data() + f * gap, base.size() - f * gap, t.pitch, bx, by, t.width, t.height);
                for (u32 k = 0; k < count; ++k)
                    add(mips.data() + levels[k].offset + f * levels[k].bytes, mips.size() - levels[k].offset - f * levels[k].bytes, levels[k].pitch, levels[k].x,
                        levels[k].y, levels[k].width, levels[k].height);
            }
            return all;
        };
        const auto before = seen();
        char what[120];
        const auto say = [&](const char *about) {
            std::snprintf(what, sizeof what, "format %u %ux%u, %u levels%s%s: %s", t.format, t.width, t.height, count, t.tiled ? ", tiled" : "", t.packed ? ", packed" : "", about);
            return what;
        };
        const auto others = [&](std::vector<u8> &region, const std::vector<byte_range> &ranges, u32 from) {
            if (ranges.empty()) return size_t{0};
            std::vector<bool> in(region.size() - from);
            for (const byte_range &p : ranges)
                for (u32 i = 0; i < p.bytes; ++i) in[p.at + i] = true;
            size_t changed = 0;
            for (size_t i = 0; i < in.size(); ++i)
                if (!in[i]) region[from + i] ^= 0xff, ++changed;
            return changed;
        };
        const size_t changed = others(base, map.base, 0) + others(mips, map.mips, map.mips_from);
        check(changed > 0, say("bytes no texel comes from"));
        check(seen() == before, say("those changed, every texel as it was"));
        const auto each_needed = [&](std::vector<u8> &region, const std::vector<byte_range> &ranges, u32 from) {
            bool all = true;
            for (size_t k = 0; k < ranges.size(); k += 1 + ranges.size() / 24)
                for (const u32 i : {0u, ranges[k].bytes / 2, ranges[k].bytes - 1}) {
                    // Its whole block: some of an edge block's texels lie outside the level.
                    const u32 block = 1u << block_bytes_log2(t.format), at = from + ((ranges[k].at + i) & ~(block - 1));
                    const std::vector<u8> was(region.begin() + at, region.begin() + at + block);
                    for (u32 j = 0; j < block; ++j) region[at + j] = static_cast<u8>(next() >> 24);
                    all &= seen() != before;
                    std::copy(was.begin(), was.end(), region.begin() + at);
                }
            return all;
        };
        if (t.width <= 256) check(each_needed(base, map.base, 0) && each_needed(mips, map.mips, map.mips_from), say("each range shows in some texel"));
    }
}

// The packed 16-bit formats: each texel at its place in the layout of 2-byte texels, by each way of swapping.
void packed_sixteen() {
    constexpr u32 pitch = 64, width = 61, height = 47;
    struct one { u32 format, value, rgba; };
    const one ones[] = {{TF_4_4_4_4, 0x8c31, 0x88cc3311}, {TF_1_5_5_5, 0x8000 | 31 | 16 << 5 | 1 << 10, 0xff0884ff},
                        {TF_5_6_5, 1 | 32 << 5 | 31 << 11, 0xffff8208}, {TF_6_5_5, 31 | 1 << 5 | 32 << 10, 0x828208ff}};
    for (const one &o : ones)
        for (const bool tiled : {false, true})
            for (u32 endian = 0; endian < 4; ++endian) {
                std::vector<u8> mem(64 * 1024);
                std::vector<u32> out(size_t{width} * height);
                bool right = true;
                for (const auto &[x, y] : {std::pair{0u, 0u}, {1u, 0u}, {2u, 0u}, {8u, 0u}, {0u, 1u}, {5u, 9u}, {33u, 2u}, {31u, 31u}, {60u, 46u}, {32u, 40u}}) {
                    std::fill(mem.begin(), mem.end(), u8{0});
                    // Its two bytes, high byte first or as the swap has them within their word.
                    const u32 at = 2 * (tiled ? tiled_offset_2d(x, y, pitch, 1) : y * pitch + x), swap = endian == 1 ? 1 : endian == 2 ? 3 : endian == 3 ? 2 : 0;
                    mem[at ^ swap] = static_cast<u8>(o.value), mem[(at + 1) ^ swap] = static_cast<u8>(o.value >> 8);
                    decode_packed16(o.format, mem.data(), mem.size(), pitch, width, height, endian, tiled, out.data());
                    for (u32 k = 0; k < out.size(); ++k) right &= out[k] == (k == y * width + x ? o.rgba : 0u);
                }
                char what[96];
                std::snprintf(what, sizeof what, "format %u, %s, endian %u: its texels at their places", o.format, tiled ? "tiled" : "linear", endian);
                check(right, what);
            }
}

// What one picture used goes, what later ones use stays (texture_index::begin_picture).
void used_once() {
    texture_index idx;
    const auto look = [&](u64 key, u64 bytes) {
        if (auto *const e = idx.held.find(key)) e->used = ++idx.use;
        else idx.held.at(key), idx.hold(key, bytes);
    };
    constexpr u64 STAYS = 1, BRIEF = 2, LATE = 3, FILM = 1000;
    size_t most = 0;
    std::vector<u64> gone;
    for (u64 picture = 0; picture < 20000; ++picture) {
        look(STAYS, 100);
        if (picture < 3) look(BRIEF, 10);
        if (picture < 2 || picture == 9) look(LATE, 7); // seen again before it would go
        look(FILM + picture, 1);
        gone.insert(gone.end(), idx.dropped.begin(), idx.dropped.end());
        idx.dropped.clear();
        most = std::max(most, idx.held.size());
        idx.begin_picture();
    }
    const auto went = [&](u64 key) { return std::count(gone.begin(), gone.end(), key); };
    check(went(STAYS) == 0 && idx.held.find(STAYS), "a texture used in every picture stays");
    check(went(BRIEF) == 1 && !idx.held.find(BRIEF), "one used in three pictures goes, once");
    check(went(LATE) == 0 && idx.held.find(LATE), "one used again stays");
    check(most < 40, "a film's pictures do not add up");
    u64 bytes = 0;
    idx.held.each([&](const texture_index::entry &e) { bytes += e.bytes; });
    check(bytes == idx.held_bytes, "the bytes held are those of what is held");
    check(idx.by_use.size() < 8192, "nor do the last uses kept for the limit");
    // Dropped and asked for again before the renderer hears of it: held, and not dropped.
    for (u32 n = 0; n < 24 && idx.dropped.empty(); ++n) idx.begin_picture();
    check(!idx.dropped.empty(), "the film's last ones go too");
    if (!idx.dropped.empty()) {
        const u64 back = idx.dropped.front();
        look(back, 1);
        check(std::count(idx.dropped.begin(), idx.dropped.end(), back) == 0, "one asked for again is taken off the list");
    }
}

// A picture is a flip, or a resolve into the front buffer where the game does not flip; and what comes back stays.
void pictures_and_flipbooks() {
    for (const bool flips : {true, false}) {
        texture_index idx;
        const auto look = [&](u64 key) {
            if (auto *const e = idx.held.find(key)) e->used = ++idx.use;
            else idx.held.at(key), idx.hold(key, 1);
        };
        u64 made = 0;
        for (u64 n = 1; n <= 3000; ++n) {
            const u64 page = 1 + n % 30; // a flipbook of 30, each shown for one picture
            made += idx.held.find(page) == nullptr;
            look(page), look(1000 + n);
            idx.dropped.clear();
            idx.pictures_shown(flips ? n : 7, flips ? n / 10 : n);
        }
        check(idx.picture >= 3000 && idx.picture < 3010, "a game's pictures, by its flips or by its resolves into the front buffer");
        check(idx.held.size() < 70, "its films' let go either way");
        check(made <= 60, "a flipbook's pages are made twice at most");
    }
}

// The blocks as a host's BC image takes them, row by row without gaps and swapped: decoded as they lie there, the texels of the
// texture's own decode, at a packed tail's place, under a block's size and past the end of its bytes.
void blocks_untiled() {
    u32 seed = 4242;
    const auto next = [&seed] { return seed = seed * 1664525u + 1013904223u; };
    struct shape { u32 format, pitch, x, y, width, height, endian; bool tiled; };
    const shape shapes[] = {{TF_DXT1, 128, 0, 0, 128, 128, 1, true}, {TF_DXT1, 64, 0, 0, 60, 33, 2, false}, {TF_DXT1, 32, 16, 0, 16, 16, 1, true},
                            {TF_DXT1, 32, 4, 8, 2, 1, 1, true},      {TF_DXT2_3, 256, 0, 0, 200, 120, 1, true}, {TF_DXT4_5, 128, 0, 0, 128, 64, 1, true},
                            {TF_DXT4_5, 32, 8, 16, 7, 5, 3, true},   {TF_DXN, 256, 0, 0, 200, 120, 1, true},    {TF_DXT5A, 64, 0, 0, 64, 64, 2, true},
                            {TF_DXT5A, 32, 0, 0, 1, 1, 0, false}};
    for (const shape &t : shapes)
        for (const bool cut : {false, true}) {
            check(texture_bc(t.format) != 0, "a format a host has blocks for");
            std::vector<u8> mem(compressed_bytes(t.format, t.pitch, t.y + t.height, t.tiled) / (cut ? 2 : 1));
            for (u8 &b : mem) b = static_cast<u8>(next() >> 24);
            const u32 w = t.x + t.width, h = t.y + t.height, across = (t.width + 3) / 4, down = (t.height + 3) / 4;
            std::vector<u32> whole(size_t{w} * h), again(size_t{t.width} * t.height);
            decode_compressed(t.format, mem.data(), mem.size(), t.pitch, w, h, t.endian, t.tiled, whole.data());
            std::vector<u8> blocks(((size_t{across} * down) << block_bytes_log2(t.format)) + 16, 0xa5);
            untile_blocks(t.format, mem.data(), mem.size(), t.pitch, t.x, t.y, t.width, t.height, t.endian, t.tiled, blocks.data());
            decode_compressed(t.format, blocks.data(), blocks.size() - 16, across * 4, t.width, t.height, 0, false, again.data());
            bool same = true, clear = true;
            for (u32 y = 0; y < t.height; ++y)
                for (u32 x = 0; x < t.width; ++x) same &= again[size_t{y} * t.width + x] == whole[size_t{t.y + y} * w + t.x + x];
            for (u32 i = 0; i < 16; ++i) clear &= blocks[blocks.size() - 16 + i] == 0xa5;
            char what[120];
            std::snprintf(what, sizeof what, "format %u, %ux%u at (%u,%u)%s: its blocks untiled", t.format, t.width, t.height, t.x, t.y, cut ? ", half its bytes" : "");
            check(same, what);
            check(clear, "nothing written past the last block");
        }
    for (const u32 none : {TF_DXT3A, TF_CTX1, TF_DXT1_AS_16_16_16_16, TF_DXT2_3_AS_16_16_16_16, TF_DXT4_5_AS_16_16_16_16, TF_8_8_8_8})
        check(texture_bc(none) == 0, "a format decoded by the CPU");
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

// Textures held as signed texels: those whose fetch reads every component as signed, and a DXT5A block's endpoints as signed bytes.
void signed_bytes() {
    const auto fetch = [](u32 format, u32 signs, u32 swizzle, bool integer = false) {
        return std::array<u32, 6>{2u | signs << 2, format, 0, u32{integer} | swizzle << 1, 0, 0};
    };
    constexpr u32 XYZW = 0 | 1 << 3 | 2 << 6 | 3 << 9, XY01 = 0 | 1 << 3 | 4 << 6 | 5 << 9;
    check(texture_signed_bytes(fetch(TF_8_8, 0x55, XYZW).data()), "8:8, all signed");
    check(texture_signed_bytes(fetch(TF_8_8, 0x05, XY01).data()), "8:8, the two read signed, the rest constants");
    check(!texture_signed_bytes(fetch(TF_8_8, 0x05, XYZW).data()), "8:8, two of four signed");
    check(!texture_signed_bytes(fetch(TF_8_8_8_8, 0x15, XYZW).data()), "8:8:8:8, alpha unsigned");
    check(!texture_signed_bytes(fetch(TF_8_8_8_8, 0x55, XYZW, true).data()), "8:8:8:8, whole numbers");
    check(!texture_signed_bytes(fetch(TF_DXT1, 0x55, XYZW).data()), "DXT1, which no host has signed");
    check(texture_decode_bits(fetch(TF_8_8, 0x55, XYZW).data()) != texture_decode_bits(fetch(TF_8_8, 0, XYZW).data()), "the same bytes read either way are two textures");
    // Endpoints 7 and -7: the six between them 5, 3, 1, -1, -3, -5; as unsigned (7 and 249) they pass through 128. Texel t's index is t & 7.
    u8 block[8] = {7, 0xf9};
    u64 indices = 0;
    for (u32 t = 0; t < 16; ++t) indices |= u64{t & 7} << (3 * t);
    for (u32 i = 0; i < 6; ++i) block[2 + i] = static_cast<u8>(indices >> (8 * i));
    u32 out[16];
    decode_compressed(TF_DXT5A, block, sizeof block, 4, 4, 4, 0, false, out, true);
    constexpr i32 want[8] = {7, -7, 5, 3, 1, -1, -3, -5};
    bool right = true;
    for (u32 t = 0; t < 16; ++t) right &= static_cast<i8>(out[t] & 0xff) == want[t & 7];
    check(right, "a signed DXT5A block's steps");
}

// A linear 3D texture's slices lie as a stacked texture's layers, their rows rounded up to 32; a tiled one's as 2D surfaces.
void volume_slices() {
    check(volume_stride(TF_8_8_8_8, 128, 16, false) == 0x4000, "a linear 96x16x96 volume's slices 32 rows apart (Far Cry 3's ambient light)");
    check(volume_stride(TF_8_8_8_8, 128, 32, false) == 0x4000, "a linear volume of 32 rows: its slices next to each other");
    check(volume_stride(TF_8_8_8_8, 128, 33, false) == 0x8000, "a linear volume of 33 rows: 64 apart");
    check(volume_stride(TF_8_8_8_8, 32, 32, true) == 4096, "a tiled 32x32 volume's slices 4 KB apart");
}

} // namespace

int main() {
    {
        namespace X = XBOX360::XENOS;
        bool same = true;
        for (u32 f = 0; f < 64; ++f) same &= X::texture_plain_format(f) == (f == 8 || f == 9 ? 2u : f == 14 ? 6u : f);
        check(same, "formats that are another's by another name");
    }
    for (u32 endian = 0; endian < 4; ++endian) dxt1_four_colours(endian);
    texels_and_the_rest();
    blocks_untiled();
    packed_sixteen();
    used_once();
    pictures_and_flipbooks();
    dxt1_three_colours();
    dxt3_alpha();
    dxt5_alpha();
    tiled_and_linear_places();
    volume_slices();
    signed_bytes();
    if (failures) {
        std::printf("xbox360 Xenos texture tests: %d failed\n", failures);
        return 1;
    }
    std::printf("xbox360 Xenos texture tests: all passed\n");
    return 0;
}
