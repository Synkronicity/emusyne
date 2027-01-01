#include "render/xenos_renderer_vk.h"

#ifdef JSM_VULKAN
#include <cstdarg>
#include <algorithm>
#include <bit>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <limits>
#include <set>
#include <thread>
#include <tuple>
#include <deque>
#include <unordered_set>
#include <type_traits>
#include <utility>

#include "helpers/test_env.h"
#include "helpers/wall_stamp.h"
#include "helpers/ram_write_log.h"
#include "helpers/report_unmodelled.h"
#include "render/vk_context.h"
#include "render/xenos_shader_interp.h"
#include "render/xenos_zpd_reuse.h"
#include "system/xbox360/xenos_cp.h"
#include "system/xbox360/xenos_texture.h"
#include "system/xbox360/xenos_tiling.h"
#include "vma/vk_mem_alloc.h"
#include "render/xenos_recorder_calls_vk.h"
#define XXH_INLINE_ALL
#include "vendor/xxhash/xxhash.h"

namespace {

const u32 xenos_vs_spv[] = {
#include "xenos.vert.spv.inc"
};
const u32 xenos_vs_rectangles_spv[] = {
#include "xenos_rectangles.vert.spv.inc"
};
const u32 xenos_fs_spv[] = {
#include "xenos.frag.spv.inc"
};
const u32 xenos_fs_depth_spv[] = {
#include "xenos_depth.frag.spv.inc"
};
// The same two with a fetch's pieces (xenos_ops.glsl, XENOS_PIECES).
const u32 xenos_fs_pieces_spv[] = {
#include "xenos_pieces.frag.spv.inc"
};
const u32 xenos_fs_depth_pieces_spv[] = {
#include "xenos_depth_pieces.frag.spv.inc"
};
const u32 xenos_fs_rounded_spv[] = {
#include "xenos_rounded.frag.spv.inc"
};
// The three without pieces with point-sampled reads moved (xenos_ops.glsl, XENOS_NUDGED; fetch_nudge).
const u32 xenos_fs_nudged_spv[] = {
#include "xenos_nudged.frag.spv.inc"
};
const u32 xenos_fs_depth_nudged_spv[] = {
#include "xenos_depth_nudged.frag.spv.inc"
};
const u32 xenos_fs_rounded_nudged_spv[] = {
#include "xenos_rounded_nudged.frag.spv.inc"
};
// The shader interpreter's skeletons (xenos_interp.vert, .frag; the depth-exporting one; the one that rounds its depth), each in its
// three sizes (xenos_interpreter::size), and a rectangle list's vertex shader.
const u32 xenos_interp_vs_any_spv[] = {
#include "xenos_interp_vert_any.spv.inc"
};
const u32 xenos_interp_fs_any_spv[] = {
#include "xenos_interp_frag_any.spv.inc"
};
const u32 xenos_interp_fs_depth_any_spv[] = {
#include "xenos_interp_frag_depth_any.spv.inc"
};
const u32 xenos_interp_fs_rounded_any_spv[] = {
#include "xenos_interp_frag_rounded_any.spv.inc"
};
const u32 xenos_interp_vs_small_spv[] = {
#include "xenos_interp_vert_small.spv.inc"
};
const u32 xenos_interp_fs_small_spv[] = {
#include "xenos_interp_frag_small.spv.inc"
};
const u32 xenos_interp_fs_depth_small_spv[] = {
#include "xenos_interp_frag_depth_small.spv.inc"
};
const u32 xenos_interp_fs_rounded_small_spv[] = {
#include "xenos_interp_frag_rounded_small.spv.inc"
};
const u32 xenos_interp_vs_middle_spv[] = {
#include "xenos_interp_vert_middle.spv.inc"
};
const u32 xenos_interp_fs_middle_spv[] = {
#include "xenos_interp_frag_middle.spv.inc"
};
const u32 xenos_interp_fs_depth_middle_spv[] = {
#include "xenos_interp_frag_depth_middle.spv.inc"
};
const u32 xenos_interp_fs_rounded_middle_spv[] = {
#include "xenos_interp_frag_rounded_middle.spv.inc"
};
const u32 xenos_interp_vs_rectangles_spv[] = {
#include "xenos_interp_vert_rectangles.spv.inc"
};
const u32 xenos_resolve_spv[] = {
#include "xenos_resolve.comp.spv.inc"
};
const u32 xenos_export_spv[] = {
#include "xenos_export.comp.spv.inc"
};
const u32 xenos_lay_spv[] = {
#include "xenos_lay.comp.spv.inc"
};
const u32 xenos_zpd_spv[] = {
#include "xenos_zpd.comp.spv.inc"
};
const u32 xenos_untile_spv[] = {
#include "xenos_untile.comp.spv.inc"
};
const u32 xenos_resolve_1_spv[] = {
#include "xenos_resolve_1.comp.spv.inc"
};
const u32 xenos_resolve_2_spv[] = {
#include "xenos_resolve_2.comp.spv.inc"
};
const u32 xenos_resolve_3_spv[] = {
#include "xenos_resolve_3.comp.spv.inc"
};
const u32 xenos_resolve_4_spv[] = {
#include "xenos_resolve_4.comp.spv.inc"
};
const u32 xenos_resolve_5_spv[] = {
#include "xenos_resolve_5.comp.spv.inc"
};
const u32 xenos_resolve_6_spv[] = {
#include "xenos_resolve_6.comp.spv.inc"
};
const u32 xenos_resolve_7_spv[] = {
#include "xenos_resolve_7.comp.spv.inc"
};
const u32 xenos_resolve_8_spv[] = {
#include "xenos_resolve_8.comp.spv.inc"
};
const u32 xenos_resolve_9_spv[] = {
#include "xenos_resolve_9.comp.spv.inc"
};
const u32 xenos_resolve_10_spv[] = {
#include "xenos_resolve_10.comp.spv.inc"
};
const u32 xenos_resolve_11_spv[] = {
#include "xenos_resolve_11.comp.spv.inc"
};
const u32 xenos_resolve_12_spv[] = {
#include "xenos_resolve_12.comp.spv.inc"
};
const u32 xenos_resolve_13_spv[] = {
#include "xenos_resolve_13.comp.spv.inc"
};
const u32 xenos_resolve_14_spv[] = {
#include "xenos_resolve_14.comp.spv.inc"
};
const u32 xenos_resolve_15_spv[] = {
#include "xenos_resolve_15.comp.spv.inc"
};
const u32 xenos_words_spv[] = {
#include "xenos_words.comp.spv.inc"
};
const u32 xenos_untile_1_spv[] = {
#include "xenos_untile_1.comp.spv.inc"
};
const u32 xenos_depth_sample_spv[] = {
#include "xenos_depth_sample.comp.spv.inc"
};
const u32 xenos_colour_sample_spv[] = {
#include "xenos_colour_sample.comp.spv.inc"
};
const u32 xenos_edram_copy_vs_spv[] = {
#include "xenos_edram_copy.vert.spv.inc"
};
const u32 xenos_edram_copy_d0m0s0_spv[] = {
#include "xenos_edram_copy_d0m0s0.frag.spv.inc"
};
const u32 xenos_edram_copy_d0m0s1_spv[] = {
#include "xenos_edram_copy_d0m0s1.frag.spv.inc"
};
const u32 xenos_edram_copy_d0m1s0_spv[] = {
#include "xenos_edram_copy_d0m1s0.frag.spv.inc"
};
const u32 xenos_edram_copy_d0m1s1_spv[] = {
#include "xenos_edram_copy_d0m1s1.frag.spv.inc"
};
const u32 xenos_edram_copy_d1m0s0_spv[] = {
#include "xenos_edram_copy_d1m0s0.frag.spv.inc"
};
const u32 xenos_edram_copy_d1m0s1_spv[] = {
#include "xenos_edram_copy_d1m0s1.frag.spv.inc"
};
const u32 xenos_edram_copy_d1m1s0_spv[] = {
#include "xenos_edram_copy_d1m1s0.frag.spv.inc"
};
const u32 xenos_edram_copy_d1m1s1_spv[] = {
#include "xenos_edram_copy_d1m1s1.frag.spv.inc"
};
const u32 xenos_edram_copy_d2m0s0_spv[] = {
#include "xenos_edram_copy_d2m0s0.frag.spv.inc"
};
const u32 xenos_edram_copy_d2m0s1_spv[] = {
#include "xenos_edram_copy_d2m0s1.frag.spv.inc"
};
const u32 xenos_edram_copy_d2m1s0_spv[] = {
#include "xenos_edram_copy_d2m1s0.frag.spv.inc"
};
const u32 xenos_edram_copy_d2m1s1_spv[] = {
#include "xenos_edram_copy_d2m1s1.frag.spv.inc"
};
const u32 xenos_edram_copy_d3m0s0_spv[] = {
#include "xenos_edram_copy_d3m0s0.frag.spv.inc"
};
const u32 xenos_edram_copy_d3m0s1_spv[] = {
#include "xenos_edram_copy_d3m0s1.frag.spv.inc"
};
const u32 xenos_edram_copy_d3m1s0_spv[] = {
#include "xenos_edram_copy_d3m1s0.frag.spv.inc"
};
const u32 xenos_edram_copy_d3m1s1_spv[] = {
#include "xenos_edram_copy_d3m1s1.frag.spv.inc"
};
const u32 xenos_edram_copy_d5m0s0_spv[] = {
#include "xenos_edram_copy_d5m0s0.frag.spv.inc"
};
const u32 xenos_edram_copy_d5m0s1_spv[] = {
#include "xenos_edram_copy_d5m0s1.frag.spv.inc"
};
const u32 xenos_edram_copy_d5m1s0_spv[] = {
#include "xenos_edram_copy_d5m1s0.frag.spv.inc"
};
const u32 xenos_edram_copy_d5m1s1_spv[] = {
#include "xenos_edram_copy_d5m1s1.frag.spv.inc"
};
const u32 xenos_edram_copy_d7m0s0_spv[] = {
#include "xenos_edram_copy_d7m0s0.frag.spv.inc"
};
const u32 xenos_edram_copy_d7m0s1_spv[] = {
#include "xenos_edram_copy_d7m0s1.frag.spv.inc"
};
const u32 xenos_edram_copy_d7m1s0_spv[] = {
#include "xenos_edram_copy_d7m1s0.frag.spv.inc"
};
const u32 xenos_edram_copy_d7m1s1_spv[] = {
#include "xenos_edram_copy_d7m1s1.frag.spv.inc"
};

namespace X = XBOX360::XENOS;
namespace CTX = XBOX360::XENOS::CTX;

constexpr VkFormat TARGET_FORMAT = VK_FORMAT_R8G8B8A8_UNORM;
// 2:10:10:10 unsigned normalised targets (format 2): the host's own 10:10:10:2, whose word is the
// Xenos's (red bits 0-9, green 10-19, blue 20-29, alpha 30-31). Every Vulkan device renders and
// blends into it, at 32 bits a pixel, rounding as the chip does.
constexpr VkFormat PACKED10_FORMAT = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
// xenos_ops.glsl's constants block: alu[512] vec4, fetch[192], vertex_base[96], texture_binding[32],
// the alpha test and its reference, the guards met (the vertex shader's, the pixel shader's), the
// window offset the positions were moved by, the primitive's kind (xenos.frag's generated parameters),
// each colour target's scale (std430: a float array straight after the primitive's word).
constexpr u32 ALU_BYTES = 512 * 16, FETCH_AT = ALU_BYTES, VERTEX_BASE_AT = FETCH_AT + 192 * 4,
              TEXTURE_BINDING_AT = VERTEX_BASE_AT + 96 * 4, ALPHA_AT = TEXTURE_BINDING_AT + 32 * 4, GUARDS_AT = ALPHA_AT + 8,
              WINDOW_AT = ALPHA_AT + 16, PRIMITIVE_AT = ALPHA_AT + 24, COLOR_SCALE_AT = ALPHA_AT + 28, LOOPS_AT = ALPHA_AT + 44, CLAMP_AT = LOOPS_AT + 32 * 4, GUARDS_HI_AT = CLAMP_AT + 4, FETCH_FAST_AT = (GUARDS_HI_AT + 8 + 15) & ~15u,
              OPEN_LAYOUT_AT = FETCH_FAST_AT + 32 * 16, OPEN_OUTS_AT = OPEN_LAYOUT_AT + X::UCODE::open_layout::FETCHES * 32,
              CONSTANT_BYTES = OPEN_OUTS_AT + X::UCODE::open_layout::OUTS;
// As many textures as the console has fetch constants (32): Rise of the Tomb Raider draws a Syrian rock with 18, and with 16
// here its light buffer, the last, was read from whichever texture had the first binding (black, or bright, by the frame).
// (texture_bindings: how many of them the device takes.)
constexpr u32 TEXTURE_BINDINGS = 32, MAX_COMMANDS = 1024;
// Draws' constants blocks this far apart in a buffer of many: a multiple of any device's minStorageBufferOffsetAlignment
// (at most 256 by Vulkan's limits), for their dynamic offsets.
constexpr u32 BLOCK_STRIDE = (CONSTANT_BYTES + 255) & ~255u;
// The compute passes' descriptor sets a batch may take besides its draws': a resolve's encode into
// its destination's GPU copy, a pending texture's decode (xenos_resolve.comp, xenos_untile.comp).
constexpr u32 COMPUTE_SETS = 4096;
// EDRAM copies by drawing: a set each source of each copy (two images and the regions).
constexpr u32 COPY_SETS = 2048;

// xenos_ops.glsl's fetch_fast: each texture slot's fetch constant worked out once a draw rather than at
// each fetch (xenos_fetch_result, xenos_lod): y the scale its exponent adjust gives; z the LOD bias (dword 4 bits 12-21,
// signed, 1/32nds); w what else is to be done with a sample (fetch_code); x what its coordinates are moved by
// (fetch_nudge), 0 and not read but on NVIDIA's and Intel's GPUs.
// A set of formats (0-63) as a bit each: 32 slots a draw ask which sets theirs is in.
template <u32... FORMATS>
constexpr bool format_in(u32 format) { return ((u64{1} << FORMATS) | ...) >> (format & 63) & 1; }
// Whether the texels are decoded with their signs already, or carry a sign and value of their own; and the first with their exponent
// adjust too, but for those that stay as they are (X::texture_ten_words, texture_sixteen_words).
bool fetch_decoded(u32 format) { return format_in<24, 25, 26, 7, 54, 16, 17, 55, 56>(format); }
bool fetch_float(u32 format) { return format_in<22, 23, 27, 28, 29, 30, 31, 32, 36, 37, 38>(format); }
float fetch_scale(const u32 *w) {
    const i32 adjust = static_cast<i32>(w[3] << 13) >> 26;
    return !adjust || (fetch_decoded(w[1] & 0x3f) && !X::texture_ten_words(w) && !X::texture_sixteen_words(w)) ? 1.0f : std::ldexp(1.0f, adjust);
}
// What a decode multiplies by: the exponent adjust, where the shader is not the one to (fetch_scale).
float decode_scale(const u32 *w) { return X::texture_ten_words(w) || X::texture_sixteen_words(w) ? 1.0f : std::ldexp(1.0f, static_cast<i32>(w[3] << 13) >> 26); }
// Which of the image's components each of the format's four is.
std::array<u32, 4> fetch_channels(u32 format) {
    if (format <= 2 || format_in<8, 9, 22, 23, 24, 27, 30, 33, 36, 58, 59>(format)) return {0, 0, 0, 0};
    if (format_in<10, 25, 28, 31, 34, 37, 49, 60>(format)) return {0, 1, 1, 1};
    if (format_in<4, 5, 16, 17, 55, 56, 57>(format)) return {0, 1, 2, 2};
    return {0, 1, 2, 3};
}
// The constant's swizzle over the image's own components, three bits each: 0-3 a component, 4 zero, 5 one.
constexpr u32 ORDER_IDENTITY = 0 | 1 << 3 | 2 << 6 | 3 << 9;
u32 fetch_order(const u32 *w) {
    const auto channel = fetch_channels(w[1] & 0x3f);
    u32 order = 0;
    for (u32 i = 0; i < 4; ++i) {
        const u32 sel = (w[3] >> (1 + 3 * i)) & 7;
        order |= (sel < 4 ? channel[sel] : sel == 5 ? 5u : 4u) << (3 * i);
    }
    return order;
}
// What is left for the shader to do with a sample of what a slot's fetch constant `w` names, in its swizzle's order (the image
// view gives that: ordered_view): xenos_ops.glsl's xenos_texel_signs has the bits. 0: the scale alone.
u32 fetch_code(const u32 *w) {
    const u32 format = w[1] & 0x3f, order = fetch_order(w);
    const bool signless = fetch_decoded(format) || fetch_float(format);
    u32 code = signless ? 0 : (w[3] & 1) << 8, fixed = 0, ones = 0;
    for (u32 i = 0; i < 4; ++i) {
        const u32 from = (order >> (3 * i)) & 7, sel = (w[3] >> (1 + 3 * i)) & 7;
        if (from >= 4) fixed |= 1u << (9 + i), ones |= from == 5;
        else if (!signless) code |= ((w[0] >> (2 + 2 * sel)) & 3) << (2 * i);
    }
    return !code && (!ones || fetch_scale(w) == 1.0f) ? 0 : code | fixed;
}
// Whether xenos_result_common has it: no integers, no component signed (1), none the swizzle makes 1 under a scale.
bool fetch_common(u32 code, const u32 *w) { return !(code & 0x100) && !(code & ~(code >> 1) & 0x55) && (!(code & 0x1e00) || fetch_scale(w) == 1.0f); }
// What a sample of it is at most (xenos_shader_generator's FETCH_ values; 0: not known): the formats the renderer holds as
// normalised texels or decodes to finite floats, depth, and half floats (the chip's have no infinity or NaN: the shader keeps
// them so). 32-bit floats may be anything.
u16 fetch_bound(const u32 *w) {
    const u32 format = w[1] & 0x3f;
    if ((static_cast<i32>(w[3] << 13) >> 26) > 0) return 0; // scaled up
    if (X::texture_depth(format)) return xenos_shader_generator::FETCH_UNIT;
    if (format_in<24, 25, 26, 27, 28, 29, 30, 31, 32>(format) && fetch_float(format)) return xenos_shader_generator::FETCH_HALF;
    if (fetch_float(format)) return 0;
    // Integer texels; and those decoded with their signs, which the shader is not told of.
    const bool signs = fetch_decoded(format) && ((w[0] >> 2) & 0xff);
    return (w[3] & 1) || signs ? xenos_shader_generator::FETCH_FINITE : xenos_shader_generator::FETCH_UNIT;
}
// What a point-sampled texture's coordinates are moved by where the skeletons are the nudged ones (NVIDIA's and Intel's GPUs:
// setup): 1.5/1024 of a texel of its longer side (0 where it filters; a fetch's own filters are in the constant by then,
// apply_fetch_filters. A 32-bit float texture that a device cannot filter is sampled nearest and not moved). A pass that reads a
// surface one texel a pixel often asks exactly between two texels, and each GPU's own rounding of the coordinate chose one: an M4
// the later, a Quadro T2000 and an Intel UHD the earlier (Rise of the Tomb Raider's lights a texel off, dark lines along its
// edges). With this they take the later. The distance and the way are from Xenia's notes (Halo 3's lighting and an arcade game's
// logo blocky on NVIDIA's Pascal without it), less than the 1/256 of a texel a GPU's coordinates come in; what the console's chip
// does there has not been measured. The pixel shaders' not on every GPU: an addition a fetch, 0.3 percent of Rise's GPU time on a
// Steam Deck, and nothing wrong there. The memory exports' on every GPU: Rise works out each object's ambient light as a dot of a
// 40x40 surface and copies the dots into its table of constants so, and on AMD's GPUs the objects of columns 7, 14, 19, 23, 28, 33
// and 38 had their neighbours' light, others in each picture as the game's list changed: rocks and snow flickered between a few
// lights. The vertex shaders' on every GPU too, the interpreter's with them: Rise's lens flares each read whether their light is
// seen from a table a texel a light, by its number, and in one of 19 lights AMD's GPUs gave 3, 6, 7, 11, 12, 14 and 17 the answer
// of the light before: the sun shone through a cave's rock whenever one of its flares came after a seen one in the game's list.
// (The interpreter's pixel skeletons have no such move: on the GPUs whose pixel shaders have it a draw interpreted while its
// pipeline is built reads the other texel for that moment.)
float fetch_nudge(const u32 *w) {
    if (((w[3] >> 19) & 3) || ((w[3] >> 21) & 3)) return 0.0f;
    const u32 dimension = (w[5] >> 9) & 3;
    const u32 longer = dimension == 0 ? (w[2] & 0xffffff) + 1 : dimension == 2 ? std::max(w[2] & 0x7ff, (w[2] >> 11) & 0x7ff) + 1
                                                              : std::max(w[2] & 0x1fff, (w[2] >> 13) & 0x1fff) + 1;
    return 1.5f / 1024.0f / static_cast<float>(longer);
}
// (`nudged`: the slots whose shaders' skeleton moves them.)
void fetch_fast_of(const u32 *fetch, u8 *to, u32 slots, u32 nudged) {
    for (; slots; slots &= slots - 1) {
        const u32 slot = static_cast<u32>(std::countr_zero(slots));
        const u32 *w = fetch + 6 * slot;
        const float bias = static_cast<float>(static_cast<i32>(w[4] << 10) >> 22) / 32.0f;
        const u32 v[4] = {(nudged >> slot) & 1 ? std::bit_cast<u32>(fetch_nudge(w)) : 0, std::bit_cast<u32>(fetch_scale(w)), std::bit_cast<u32>(bias), fetch_code(w)};
        std::memcpy(to + 16 * slot, v, sizeof v);
    }
}

i32 signed15(u32 v) { return static_cast<i32>(v << 17) >> 17; }

// A draw's constants block, at `k` (mapped, write-combined: written once, in order, never read): what its shaders read of the
// constants, the fetch constants and what the renderer adds.
void write_constants(u8 *k, const X::render_command &c, const u32 *vertex_base, const u32 *binding, bool gamma_as_linear, bool nudged, bool open_layouts) {
    c.put_constants(k);
    for (u32 left = c.fetch_taken; left; left &= left - 1) {
        const u32 at = X::render_command::FETCH_PART * static_cast<u32>(std::countr_zero(left));
        std::memcpy(k + FETCH_AT + 4 * at, c.fetch.data() + at, 4 * X::render_command::FETCH_PART);
    }
    const u32 vertex_slots = c.vs ? c.vs->fetch_slots : 0, pixel_slots = c.ps ? c.ps->fetch_slots : 0;
    fetch_fast_of(c.fetch.data(), k + FETCH_FAST_AT, vertex_slots | pixel_slots, vertex_slots | (nudged ? pixel_slots : 0));
    // (Sixteen slots at a time, those its fetch constants' parts hold: two parts of sixteen vertex slots, six of sixteen textures.)
    for (u32 g = 0; g < 6; ++g)
        if ((c.fetch_taken >> (2 * g)) & 3) std::memcpy(k + VERTEX_BASE_AT + 64 * g, vertex_base + 16 * g, 64);
    for (u32 g = 0; g < 2; ++g)
        if ((c.fetch_taken >> (6 * g)) & 0x3f) std::memcpy(k + TEXTURE_BINDING_AT + 64 * g, binding + 16 * g, 64);
    // (Above the alpha test's bits the depth target's format, for a pixel shader that rounds: xenos_rounded.)
    const u32 alpha[2] = {(c.reg(CTX::RB_COLORCONTROL) & 0xf) | ((c.reg(CTX::RB_DEPTH_INFO) >> 16) & 1) << 4, c.reg(CTX::RB_ALPHA_REF)};
    std::memcpy(k + ALPHA_AT, alpha, sizeof alpha);
    if (open_layouts && c.vs && c.vs->layout.bound) {
        std::memcpy(k + OPEN_LAYOUT_AT, c.vs->layout.table.data(), c.vs->layout.table.size() * sizeof c.vs->layout.table[0]);
        std::memcpy(k + OPEN_OUTS_AT, c.vs->layout.outs.data(), X::UCODE::open_layout::OUTS);
    }
    // The guards met: each stage's first 32, then (at the block's end) its next 32.
    const u32 met[2] = {static_cast<u32>(c.vs_met), static_cast<u32>(c.ps_met)};
    std::memcpy(k + GUARDS_AT, met, sizeof met);
    const u32 met_hi[2] = {static_cast<u32>(c.vs_met >> 32), static_cast<u32>(c.ps_met >> 32)};
    std::memcpy(k + GUARDS_HI_AT, met_hi, sizeof met_hi);
    {
        const u32 off = c.reg(CTX::PA_SC_WINDOW_OFFSET);
        const bool moved = (c.reg(CTX::PA_SU_SC_MODE_CNTL) >> 16) & 1;
        const i32 window[2] = {moved ? signed15(off) : 0, moved ? signed15(off >> 16) : 0};
        const u32 prim = c.initiator & 0x3f, kind = prim == 1 ? 1u : (prim == 2 || prim == 3) ? 2u : 0u;
        std::memcpy(k + WINDOW_AT, window, sizeof window);
        std::memcpy(k + PRIMITIVE_AT, &kind, 4);
    }
    {
        // Each colour target's exponent bias (RB_COLORn_INFO bits 20-25, signed): its output times 2^bias.
        float scale[4];
        for (u32 i = 0; i < 4; ++i) scale[i] = std::ldexp(1.0f, static_cast<i32>(c.reg(CTX::color_info(i)) << 6) >> 26);
        std::memcpy(k + COLOR_SCALE_AT, scale, sizeof scale);
    }
    std::memcpy(k + LOOPS_AT, c.loops.data(), sizeof c.loops);
    {
        // The targets held as half floats whose own formats hold less (xenos.frag's xenos_held):
        // 2:10:10:10 unsigned normalised, 7e3 (2:10:10:10 float, and as 16:16:16:16), 16:16:16:16 fixed.
        u32 clamped = 0;
        for (u32 i = 0; i < 4; ++i) {
            const u32 g = (c.reg(CTX::color_info(i)) >> 16) & 0xf;
            // (An 8:8:8:8 gamma target held linear, gamma_as_linear: clamped as unsigned normalised, encoded
            // on its way into EDRAM's bytes.)
            clamped |= (g == 2 || (g == 1 && gamma_as_linear) ? 1u : g == 3 || g == 0xc ? 0x10u : g == 4 || g == 5 ? 0x100u : g == 1 ? 0x1000u : 0u) << i;
        }
        std::memcpy(k + CLAMP_AT, &clamped, 4);
    }
}

// xenos_resolve.comp's and xenos_untile.comp's push constants.
// xenos_colour_sample.comp's push constants.
struct colour_sample_push {
    u32 rect_x, rect_y, rect_w, rect_h, sample_index, format;
};
// xenos_depth_sample.comp's push constants.
struct depth_sample_push {
    u32 rect_x, rect_y, rect_w, rect_h;
    u32 sample_index, host_float;
};
// xenos_lay.comp's push constants.
struct lay_push {
    u32 first, count, endian;
};
// xenos_zpd.comp's Running: the count (two words), the results left out, those of them whose block was all zero, then the first
// ZPD_CASES of them: the block, its words as they were at the event, as they were found.
constexpr u32 ZPD_CASES = 20, ZPD_CASE_WORDS = 17;
constexpr VkDeviceSize ZPD_RUNNING_BYTES = 4 * (4 + ZPD_CASES * ZPD_CASE_WORDS);
// Direct3D's "not yet written" in a query's block, as its bytes lie in RAM: whoever marks one waits for a result.
constexpr u32 ZPD_MARK = 0xedfeffffu;
// xenos_zpd.comp's push constants.
struct zpd_push {
    u32 steps, window, words, counts_at;
};
// xenos_export.comp's push constants.
// Where a texture is read: a draw's shaders, or a memory export's compute shader.
constexpr VkPipelineStageFlags SAMPLING_STAGES = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
struct export_push {
    u32 count, dest_begin, dest_bytes, unused;
};
struct resolve_push {
    u32 rect_x, rect_y, rect_w, rect_h;
    u32 pitch, kind, mode, flags;
    u32 memory_bytes; // the destination's extent, from dest_offset
    float scale;
    u32 dest_offset, source;
    u32 picture_at; // where the destination's origin lies in the picture read or written: x, y << 16
};
struct untile_push {
    u32 offset, width, height, pitch;
    u32 faces, stride, tiled, endian;
    u32 kind, texel_log2, signs, memory_bytes;
    float scale;
    u32 image_format, origin_x, origin_y;
};
// xenos_resolve.comp's with SOURCE 10 to 13: the texture's decode after them.
struct resolve_texture_push {
    resolve_push to;
    u32 kind, signs, image_format;
    float scale;
    u32 at; // where the destination's origin lies in the texture: x, y << 16
};
static_assert(sizeof(resolve_push) == 52 && sizeof(untile_push) == 64 && sizeof(resolve_texture_push) == 72);

// Where a resolve's destination [base, base + need) goes among the renderer's copies (the copies
// themselves, or draw()'s walk of them through a batch): carried on (chain), every copy it overlaps
// is taken out (into `joined`, oldest write first) and the region is their union with it; else a
// copy of its own from its base (one there before taken out too: the region reaches to its end, its
// bytes past the resolve's own extent carried over by encode_resolve). The region's [first, second).
template <typename V>
std::pair<u64, u64> place_resolve(std::map<u32, V> &copies, u32 base, u32 need, bool chain, std::vector<std::pair<u32, V>> &joined) {
    joined.clear();
    u64 lo = base, hi = u64{base} + need;
    for (auto it = copies.begin(); it != copies.end();) {
        // (Carried on, one that only touches its own range is joined too: capture's chain. Touching
        // the union grown from others does not join: no run of neighbours.)
        const u64 end = u64{it->first} + it->second.size;
        const bool overlaps = (it->first < hi && end > base) || (chain && (it->first == u64{base} + need || end == base));
        if ((chain && overlaps) || it->first == base) {
            // (Not carried on, a copy from the same base larger than the resolve: the region to its end too. Its tail is
            // carried over into the new copy, which had been only the resolve's size: the carry wrote past the buffer's
            // end and Metal lost the device, now and then, from Far Cry 3's menus on: 1280x704 depth over a 1280x720
            // picture, 160 KB beyond, 2026-12-14.)
            lo = std::min<u64>(lo, it->first), hi = std::max<u64>(hi, u64{it->first} + it->second.size);
            joined.emplace_back(it->first, std::move(it->second));
            it = copies.erase(it);
        } else ++it;
    }
    std::sort(joined.begin(), joined.end(), [](const auto &a, const auto &b) { return a.second.written < b.second.written; });
    return {lo, hi};
}

// Whether a memory export takes over the end of the kept copy at `base` (render_command::export_over): the copy goes on as what
// lies before the export's destination, which begins on a page of its own (core::leave_to_export).
bool export_cuts(const X::render_command &c, u32 base, u32 size) {
    const u64 end = u64{base} + size;
    return base < c.export_begin && end > c.export_begin && end <= u64{c.export_begin} + c.export_bytes &&
           std::ranges::any_of(c.rare().export_over, [&](const auto &o) { return o.first < end && o.second > c.export_begin; });
}

// XBOX360_RENDER_JITTER=permille,max_us,seed: random pauses on the render worker, before a batch is
// recorded and before one retires (as XBOX360_JITTER's in the CPU threads' turns), for timing hangs.
void render_jitter() {
    struct config {
        u32 permille{};
        u64 max_us{1};
        u64 state{1};
    };
    static config c = [] {
        config r;
        if (const char *j = test_env("XBOX360_RENDER_JITTER")) {
            char *end{};
            r.permille = static_cast<u32>(std::strtoul(j, &end, 10));
            r.max_us = std::max<u64>(1, *end == ',' ? std::strtoull(end + 1, &end, 10) : 2000);
            r.state = (*end == ',' ? std::strtoull(end + 1, nullptr, 10) : 1) * 0x9E3779B97F4A7C15ull | 1;
            std::fprintf(stderr, "[xenos renderer] jitter: %u in 1000 batches paused up to %llu us\n", r.permille,
                         static_cast<unsigned long long>(r.max_us));
        }
        return r;
    }();
    if (!c.permille) return;
    u64 &x = c.state; // the render worker's alone
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    if (x % 1000 >= c.permille) return;
    std::this_thread::sleep_for(std::chrono::microseconds((x >> 20) % c.max_us));
}

struct push_block {
    float target[4];
    float scale[4];
    float offset[4];
    u32 control[4];
};

u32 gpu_swap(u32 v, u32 mode) {
    switch (mode & 3) {
        case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
        case 2: return std::byteswap(v);
        case 3: return (v << 16) | (v >> 16);
        default: return v;
    }
}

template<u32 Mode>
u32 swap_as(u32 v) {
    if constexpr (Mode == 1) return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
    else if constexpr (Mode == 2) return std::byteswap(v);
    else if constexpr (Mode == 3) return (v << 16) | (v >> 16);
    else return v;
}

// A draw's indices from their capture: swapped as `Mode` (VGT_DMA_SIZE's), 24 bits kept, `reset`
// (where the strip restarts; all ones where it does not, which no 24-bit index equals) made
// Vulkan's all-ones. A mode a loop, so they vectorize: a call per index had been a few per cent of
// the render worker's thread. A 16-bit index is half of the 32-bit word the swap applies to (8-in-32
// moves the halves too): the low half after the swap is the first. Past the capture: zeros.
template<u32 Mode>
void convert_indices(const u8 *bytes, size_t size, bool index_32, u32 count, u32 reset, u32 *out) {
    const auto put = [reset](u32 v) {
        v &= 0xffffff;
        return v == reset ? 0xffffffffu : v;
    };
    u32 i = 0;
    if (index_32) {
        const u32 whole = static_cast<u32>(std::min<size_t>(count, size / 4));
        for (; i < whole; ++i) {
            u32 v;
            std::memcpy(&v, bytes + 4 * static_cast<size_t>(i), 4);
            out[i] = put(swap_as<Mode>(v));
        }
        for (; i < count; ++i) out[i] = put(0);
        return;
    }
    const u32 pairs = static_cast<u32>(std::min<size_t>(count / 2, size / 4));
    for (u32 j = 0; j < pairs; ++j) {
        u32 w;
        std::memcpy(&w, bytes + 4 * static_cast<size_t>(j), 4);
        w = swap_as<Mode>(w);
        out[2 * j] = put(w & 0xffff);
        out[2 * j + 1] = put(w >> 16);
    }
    for (i = 2 * pairs; i < count; ++i) {
        u32 w = 0;
        if (4 * size_t{i / 2} < size) std::memcpy(&w, bytes + 4 * size_t{i / 2}, std::min<size_t>(4, size - 4 * size_t{i / 2}));
        w = swap_as<Mode>(w);
        out[i] = put((i & 1) ? w >> 16 : w & 0xffff);
    }
}

// Xenos's 20e4 depth (D24FS8; Xenia's notes give [0, 2)): a 4-bit exponent biased by 15 and a 20-bit
// mantissa, 0 the denormals (the mantissa times 2^-34). Rounded to nearest even.
u32 float_to_20e4(float f) {
    if (!(f > 0.0f)) return 0;
    if (f >= 2.0f) return 0xffffff;
    int e = 0;
    const double m = std::frexp(static_cast<double>(f), &e); // f = m 2^e, m in [0.5, 1)
    int exponent = e - 1 + 15;
    if (exponent <= 0) return static_cast<u32>(std::nearbyint(std::ldexp(static_cast<double>(f), 34)));
    u32 mantissa = static_cast<u32>(std::nearbyint((2.0 * m - 1.0) * 1048576.0));
    if (mantissa == 1u << 20) mantissa = 0, ++exponent;
    if (exponent > 15) return 0xffffff;
    return static_cast<u32>(exponent) << 20 | mantissa;
}
float half_to_float(u16 h) {
    const u32 e = (h >> 10) & 0x1f, m = h & 0x3ff;
    const float v = e == 31 ? (m ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity())
                    : e     ? std::ldexp(1.0f + static_cast<float>(m) / 1024.0f, static_cast<int>(e) - 15)
                            : std::ldexp(static_cast<float>(m), -24);
    return (h & 0x8000) ? -v : v;
}
// To a half float, rounded to nearest even; past the largest half, infinity.
u32 float_to_half(float f) {
    const u32 b = std::bit_cast<u32>(f), sign = (b >> 16) & 0x8000;
    const i32 e = static_cast<i32>((b >> 23) & 0xff) - 127 + 15;
    u32 m = b & 0x7fffff;
    if (((b >> 23) & 0xff) == 0xff) return sign | 0x7c00 | (m ? 0x200 : 0);
    if (e >= 31) return sign | 0x7c00;
    if (e <= 0) {
        if (e < -10) return sign;
        m |= 0x800000;
        const u32 shift = static_cast<u32>(14 - e), half = 1u << (shift - 1);
        u32 h = m >> shift;
        const u32 rest = m & ((1u << shift) - 1);
        if (rest > half || (rest == half && (h & 1))) ++h;
        return sign | h;
    }
    u32 h = static_cast<u32>(e) << 10 | m >> 13;
    const u32 rest = m & 0x1fff;
    if (rest > 0x1000 || (rest == 0x1000 && (h & 1))) ++h;
    return sign | h;
}
// Xenos's 7e3 (2:10:10:10 float targets; Xenia's notes give [0, 32)): a 3-bit exponent biased by 3
// and a 7-bit mantissa, 0 the denormals (the mantissa times 2^-9).
float from_7e3(u32 v) {
    const u32 e = (v >> 7) & 7, m = v & 0x7f;
    return e ? std::ldexp(1.0f + static_cast<float>(m) / 128.0f, static_cast<int>(e) - 3) : std::ldexp(static_cast<float>(m), -9);
}
float from_20e4(u32 v) {
    const u32 e = (v >> 20) & 15, m = v & 0xfffff;
    return e ? std::ldexp(1.0f + static_cast<float>(m) / 1048576.0f, static_cast<int>(e) - 15) : std::ldexp(static_cast<float>(m), -34);
}

// RB_BLENDCONTROL's factors and functions (Xenia's BlendFactor, BlendOp); the capture refused the rest.
VkBlendFactor blend_factor(u32 f) {
    switch (f) {
        case 0: return VK_BLEND_FACTOR_ZERO;
        case 1: return VK_BLEND_FACTOR_ONE;
        case 4: return VK_BLEND_FACTOR_SRC_COLOR;
        case 5: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 6: return VK_BLEND_FACTOR_SRC_ALPHA;
        case 7: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 8: return VK_BLEND_FACTOR_DST_COLOR;
        case 9: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case 10: return VK_BLEND_FACTOR_DST_ALPHA;
        case 11: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        // The constant colour (RB_BLEND_RED-ALPHA, set per draw as the blend constants; Halo 3's).
        case 12: return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case 13: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        case 14: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
        case 15: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
        default: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    }
}
VkBlendOp blend_op(u32 f) {
    switch (f) {
        case 1: return VK_BLEND_OP_SUBTRACT;
        case 2: return VK_BLEND_OP_MIN;
        case 3: return VK_BLEND_OP_MAX;
        case 4: return VK_BLEND_OP_REVERSE_SUBTRACT;
        default: return VK_BLEND_OP_ADD;
    }
}
VkPrimitiveTopology topology(u32 prim) {
    switch (prim) {
        case 1: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        case 2: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        case 3: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
        case 5: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
        case 6: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
        default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
}
// Xenia's ClampMode: 0 repeat, 1 mirrored repeat, 2 clamp to edge, 3 mirror clamp to edge, 4 clamp to
// half way, 5 mirror clamp to half way, 6 clamp to border, 7 mirror clamp to border; those the host
// lacks as its nearest (the capture reports them).
VkSamplerAddressMode address_mode(u32 clamp) {
    switch (clamp) {
        case 1: case 3: case 5: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case 2: case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case 6: case 7: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

// XBOX360_DEBUG_FULL_BARRIERS=1 (a debugging aid): every barrier the renderer records between its own commands made
// all-commands and all-memory (a hazard a barrier's narrower scope leaves is gone), and one at each batch's start.
bool full_barriers() {
    static const bool on = [] {
        const char *v = test_env("XBOX360_DEBUG_FULL_BARRIERS");
        return v && v[0] == '1';
    }();
    return on;
}
void widen(VkPipelineStageFlags &src_stage, VkPipelineStageFlags &dst_stage, VkAccessFlags &src_access, VkAccessFlags &dst_access) {
    if (!full_barriers()) return;
    src_stage = dst_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    src_access |= VK_ACCESS_MEMORY_WRITE_BIT;
    dst_access |= VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
}

void image_barrier(VkCommandBuffer cb, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags src_access,
                   VkAccessFlags dst_access, VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage) {
    widen(src_stage, dst_stage, src_access, dst_access);
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = from;
    b.newLayout = to;
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1};
    vkCmdPipelineBarrier(cb, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

u64 mix(u64 h, u64 v) { return (h ^ v) * 0x100000001b3ull; }

// RB_SURFACE_INFO's MSAA mode: 1, 2 or 4 samples.
VkSampleCountFlagBits samples_of(u32 msaa) {
    return msaa == 2 ? VK_SAMPLE_COUNT_4_BIT : msaa == 1 ? VK_SAMPLE_COUNT_2_BIT : VK_SAMPLE_COUNT_1_BIT;
}

// Xenos's 2x sample positions, where the host can place them (vk_context sample_locations_2x): sample
// 0 left and below the pixel's centre, 1 right and above (0.25, 0.75) and (0.75, 0.25); the host's
// standard 2x pattern is the other diagonal, (0.75, 0.75) and (0.25, 0.25). Found from Mirror's Edge
// (2026-12-13): its depth pre-pass, 2x, is drawn shifted (-0.25, +0.25) (viewport offset 639.75,
// 360.25) so that sample 0 sits on the pixel's centre, and its resolve of sample 0, written back into
// a 1x target less 1e-6, is what its 1x passes test GEQUAL against. With the host's sample 0 there the
// depth came half a pixel off: its first-person arm, near and steep, failed the test at 83% of its
// pixels and was drawn see-through mid-motion. Sample 1's place inferred (the other corner).
//
// Of static life, all of it: Intel's driver for Windows reads them after the pipeline is made. Given from the stack, as Vulkan
// allows, both samples came to lie on the pixel's corner (0, 0), or in some runs one pipeline had other places than its fellows:
// Red Dead's passes that test their depth EQUAL against the pass before lost whole objects (in 10 of 15 runs; so, in none of 8).
const VkPipelineSampleLocationsStateCreateInfoEXT &xenos_2x_places() {
    static constexpr VkSampleLocationEXT locations[2]{{0.25f, 0.75f}, {0.75f, 0.25f}};
    static const VkPipelineSampleLocationsStateCreateInfoEXT state = [] {
        VkPipelineSampleLocationsStateCreateInfoEXT s{VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT};
        s.sampleLocationsEnable = VK_TRUE;
        s.sampleLocationsInfo = {VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT};
        s.sampleLocationsInfo.sampleLocationsPerPixel = VK_SAMPLE_COUNT_2_BIT;
        s.sampleLocationsInfo.sampleLocationGridSize = {1, 1};
        s.sampleLocationsInfo.sampleLocationsCount = 2;
        s.sampleLocationsInfo.pSampleLocations = locations;
        return s;
    }();
    return state;
}

// A pipeline's multisample state for RB_SURFACE_INFO's mode: a 2x one's samples where Xenos has them, on a host that can.
VkPipelineMultisampleStateCreateInfo multisample_of(const vk_context *vk, u32 msaa) {
    VkPipelineMultisampleStateCreateInfo m{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    m.rasterizationSamples = samples_of(msaa);
    if (vk->sample_locations_2x && m.rasterizationSamples == VK_SAMPLE_COUNT_2_BIT) m.pNext = &xenos_2x_places();
    return m;
}

// `placed`: a 2x depth image drawn with Xenos's sample positions (make_image's flag). A layout change
// must be told them, for a driver that unpacks compressed depth in it.
void depth_barrier(VkCommandBuffer cb, VkImage image, bool placed, VkImageLayout from, VkImageLayout to, VkAccessFlags src_access,
                   VkAccessFlags dst_access, VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage,
                   u32 src_family = VK_QUEUE_FAMILY_IGNORED, u32 dst_family = VK_QUEUE_FAMILY_IGNORED) {
    widen(src_stage, dst_stage, src_access, dst_access);
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    if (placed) {
        // (Of static life too: a recorded command keeps the pointer, not what it points to.)
        b.pNext = &xenos_2x_places().sampleLocationsInfo;
    }
    b.oldLayout = from;
    b.newLayout = to;
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.srcQueueFamilyIndex = src_family;
    b.dstQueueFamilyIndex = dst_family;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

} // namespace

template struct render_worker<xenos_renderer>;

bool xenos_render_worker::start(vk_context *context, const std::string &shader_pack, bool background) {
    if (running()) return true;
    renderer.set_shader_pack(shader_pack);
    if (!renderer.setup(context)) return false;
    renderer.copies_ahead();
    if (!background) renderer.wait_pack(), renderer.wait_interp();
    launch("xenos-render");
    return true;
}

// XBOX360_POISON=n (a debugging aid): every buffer and image the renderer makes or takes from a pool filled with what n gives before
// it is used. What reads one before it is written differs then between n = 1 and n = 2; else fresh memory hides it, zeros here and
// another program's leavings on another driver. Not filled: the
// block-compressed images, which a clear cannot fill, and the draws' arenas after their first use, which hold older draws' data.
static u32 poison_of() {
    static const u32 n = [] {
        const char *v = test_env("XBOX360_POISON");
        const u32 kind = v ? static_cast<u32>(std::strtoul(v, nullptr, 0)) : 0;
        if (kind) std::fprintf(stderr, "[xenos renderer] XBOX360_POISON=%u: fresh buffers and images are filled before use\n", kind);
        return kind;
    }();
    return n;
}
void xenos_renderer::poison(const image &i, u32 levels) {
    if ((i.format >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && i.format <= VK_FORMAT_BC7_SRGB_BLOCK)) return;
    const float v = poison_of() == 1 ? 0.8f : 0.3f;
    const bool depth = i.format == depth_format;
    const VkImageSubresourceRange all{depth ? VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT} : VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT}, 0, levels, 0, 1};
    VkCommandBuffer cb = vk->begin_oneshot();
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = i.handle;
    b.subresourceRange = all;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    if (depth) {
        const VkClearDepthStencilValue value{v, poison_of() == 1 ? 0xa5u : 0x5au};
        vkCmdClearDepthStencilImage(cb, i.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &all);
    } else {
        const VkClearColorValue value{{v, 1.0f - v, v * 0.5f, 1.0f}};
        vkCmdClearColorImage(cb, i.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &all);
    }
    end_oneshot(cb);
}

// The use of a buffer the host writes once, in order, and never reads (the draws' constants): memory it writes through its
// write-combining buffers where there is such. In cached memory each line is first read, to be written over: writing them had
// been 10 % of the host threads' time in Far Cry 3 on a Steam Deck, 8 % so. Nothing may read one back: such reads are very
// slow. (A use no other buffer has: the pool keeps them apart by it.)
static constexpr VkBufferUsageFlags WRITTEN_ONCE = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;

bool xenos_renderer::make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, buffer &out) {
    if (!make_buffer_as_it_is(size, usage, out)) return false;
    if (poison_of()) {
        std::memset(out.mapped, poison_of() == 1 ? 0xa5 : 0x3c, static_cast<size_t>(out.size));
        vmaFlushAllocation(vk->allocator, out.allocation, 0, VK_WHOLE_SIZE);
    }
    return true;
}
bool xenos_renderer::make_buffer_as_it_is(VkDeviceSize size, VkBufferUsageFlags usage, buffer &out) {
    // A size class: the next power of two from 4 KB.
    VkDeviceSize cls = 4096;
    while (cls < size) cls <<= 1;
    if (pool_log && !((pool_counts[0] + pool_counts[1]) % 20000) && pool_counts[1])
        std::fprintf(stderr, "[xenos renderer] pools: buffers reused %llu, made %llu, pooled %llu, destroyed %llu, "
                             "evicted %llu; %zu MB pooled\n",
                     static_cast<unsigned long long>(pool_counts[0]), static_cast<unsigned long long>(pool_counts[1]),
                     static_cast<unsigned long long>(pool_counts[2]), static_cast<unsigned long long>(pool_counts[3]),
                     static_cast<unsigned long long>(pool_counts[4]), pooled_bytes >> 20);
    if (auto &pool = buffer_pool[{usage, cls}]; !pool.empty()) {
        out = pool.back();
        pool.pop_back();
        pooled_bytes -= static_cast<size_t>(out.size);
        ++pool_counts[0];
        return true;
    }
    ++pool_counts[1];
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = cls;
    bi.usage = usage;
    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    aci.flags = (usage == WRITTEN_ONCE ? VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT : VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT) | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo info{};
    VkResult r = vmaCreateBuffer(vk->allocator, &bi, &aci, &out.handle, &out.allocation, &info);
    if (r != VK_SUCCESS) {
        char what[96];
        std::snprintf(what, sizeof what, "a buffer of %llu bytes (usage %x)", static_cast<unsigned long long>(cls), usage);
        if (!make_room(what, r)) return false;
        r = vmaCreateBuffer(vk->allocator, &bi, &aci, &out.handle, &out.allocation, &info);
        if (r != VK_SUCCESS) return out = {}, false;
    }
    out.mapped = info.pMappedData;
    out.size = bi.size;
    out.usage = usage;
    return out.mapped != nullptr;
}

void xenos_renderer::say_memory(const char *when) const {
    VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
    vmaGetHeapBudgets(vk->allocator, budgets);
    const VkPhysicalDeviceMemoryProperties *properties = nullptr;
    vmaGetMemoryProperties(vk->allocator, &properties);
    u64 held = 0, blocks = 0, count = 0, block_count = 0;
    for (u32 h = 0; h < properties->memoryHeapCount; ++h)
        held += budgets[h].statistics.allocationBytes, blocks += budgets[h].statistics.blockBytes, count += budgets[h].statistics.allocationCount,
            block_count += budgets[h].statistics.blockCount;
    size_t pooled_images = 0, idle_images = 0, idle_buffers = 0, target_bytes = 0, copies = 0, vertices = 0;
    for (const auto &[key, pool] : image_pool)
        for (const auto &i : pool) pooled_images += i.bytes(), ++idle_images;
    for (const auto &[key, pool] : buffer_pool) idle_buffers += pool.size();
    for (const auto &[key, t] : targets) target_bytes += size_t{t.img.width} * t.img.height * t.img.samples * (t.depth ? 5 : t.img.format == VK_FORMAT_R32G32B32A32_SFLOAT ? 16 : t.img.format == TARGET_FORMAT || t.img.format == PACKED10_FORMAT || t.img.format == VK_FORMAT_R32_SFLOAT ? 4 : 8);
    for (const auto &[base, m] : memories) copies += m.size;
    size_t picture_bytes = 0;
    for (const auto &[at, k] : pictures) picture_bytes += k.img.bytes();
    kept_buffers.each([&](const kept_buffer &k) { vertices += k.bytes; });
    kept_index_buffers.each([&](const kept_buffer &k) { vertices += k.bytes; });
    std::fprintf(stderr, "[xenos memory] %s: the device's %llu MB in %llu allocations (%llu MB of %llu blocks): textures %zu MB (%zu), decodes %llu MB (%zu), "
                         "idle pools %zu MB (%zu images of %zu MB, %zu buffers), resolves' pictures %zu MB (%zu), EDRAM targets %zu MB (%zu), resolves' copies %zu MB (%zu), vertices and indices %zu MB; "
                         "pipelines %zu, shaders %zu\n",
                 when, static_cast<unsigned long long>(held >> 20), static_cast<unsigned long long>(count), static_cast<unsigned long long>(blocks >> 20),
                 static_cast<unsigned long long>(block_count),
                 texture_cache_bytes >> 20, texture_cache.size(), static_cast<unsigned long long>(decode_cache_bytes >> 20), decode_cache.size(), pooled_bytes >> 20,
                 idle_images, pooled_images >> 20, idle_buffers, picture_bytes >> 20, pictures.size(), target_bytes >> 20, targets.size(), copies >> 20, memories.size(), vertices >> 20, pipelines.size(), modules.size());
}

// Something could not be made: said, with what the device holds, and the pools' idle buffers and images freed for another try.
// False where none were held.
// A query's result left out: its block at the event and as it was found.
static void say_left_out(u32 at, const u32 *was, const u32 *now, bool earlier) {
    std::fprintf(stderr, "[xenos zpd] block %08x not written:", at);
    for (u32 n = 0; n < 8; ++n) std::fprintf(stderr, " %08x", std::byteswap(was[n]));
    std::fprintf(stderr, " at the event,");
    for (u32 n = 0; n < 8; ++n) std::fprintf(stderr, " %08x", std::byteswap(now[n]));
    std::fprintf(stderr, " now%s\n", earlier ? "; another result for it was still to come at the event" : "");
}
// X::texture_bc's, by its number.
static constexpr VkFormat BLOCK_FORMATS[6] = {VK_FORMAT_UNDEFINED,       VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC2_UNORM_BLOCK,
                                              VK_FORMAT_BC3_UNORM_BLOCK, VK_FORMAT_BC4_UNORM_BLOCK,      VK_FORMAT_BC5_UNORM_BLOCK};

bool xenos_renderer::make_room(const char *what, VkResult r) {
    const size_t pooled = pooled_bytes;
    if (rooms_made++ < 40) {
        VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
        vmaGetHeapBudgets(vk->allocator, budgets);
        const VkPhysicalDeviceMemoryProperties *properties = nullptr;
        vmaGetMemoryProperties(vk->allocator, &properties);
        std::string heaps;
        char text[160];
        for (u32 h = 0; h < properties->memoryHeapCount; ++h)
            std::snprintf(text, sizeof text, " heap %u: %llu MB in %u allocations, %llu MB of blocks, budget %llu;", h,
                          static_cast<unsigned long long>(budgets[h].statistics.allocationBytes >> 20), budgets[h].statistics.allocationCount,
                          static_cast<unsigned long long>(budgets[h].statistics.blockBytes >> 20), static_cast<unsigned long long>(budgets[h].budget >> 20)),
                heaps += text;
        std::fprintf(stderr, "[xenos renderer] %s could not be made (VkResult %d); the pools' %zu MB freed for another try;%s %zu EDRAM targets, %zu viewed images\n", what,
                     static_cast<int>(r), pooled >> 20, heaps.c_str(), targets.size(), viewed_images.size());
    }
    const bool some = !buffer_pool.empty() || !image_pool.empty() || releasing();
    drain_pools(); // (waits for what is on its way back)
    return some;
}

bool xenos_renderer::pool_room(size_t bytes) {
    if (bytes > pool_limit / 4) return false;
    while (pooled_bytes + bytes > pool_limit) {
        // The pool whose first (longest pooled) entry is oldest gives it up.
        std::vector<buffer> *bs = nullptr;
        std::vector<image> *is = nullptr;
        u64 oldest = ~u64{};
        for (auto &[key, pool] : buffer_pool)
            if (!pool.empty() && pool.front().pooled_at < oldest) oldest = pool.front().pooled_at, bs = &pool;
        for (auto &[key, pool] : image_pool)
            if (!pool.empty() && pool.front().pooled_at < oldest) oldest = pool.front().pooled_at, is = &pool, bs = nullptr;
        if (is) {
            image &i = is->front();
            pooled_bytes -= i.bytes();
            release({i}, {});
            is->erase(is->begin());
        } else if (bs) {
            buffer &b = bs->front();
            pooled_bytes -= static_cast<size_t>(b.size);
            release({}, {b});
            bs->erase(bs->begin());
        } else {
            return false;
        }
        ++pool_counts[4];
    }
    return true;
}

void xenos_renderer::free_buffer(buffer &b) {
    if (!b.handle) return;
    if (b.usage && pool_room(static_cast<size_t>(b.size))) {
        pooled_bytes += static_cast<size_t>(b.size);
        b.pooled_at = ++pool_clock, b.pooled_in = batch_number;
        buffer_pool[{b.usage, b.size}].push_back(b);
        ++pool_counts[2];
    } else {
        vmaDestroyBuffer(vk->allocator, b.handle, b.allocation);
        ++pool_counts[3];
    }
    b = {};
}

bool xenos_renderer::storable(VkFormat format, u32 &image_format) {
    switch (format) {
        case TARGET_FORMAT: image_format = 0; break;
        case VK_FORMAT_R32_SFLOAT: image_format = 1; break;
        case VK_FORMAT_R32G32_SFLOAT: image_format = 2; break;
        case VK_FORMAT_R32G32B32A32_SFLOAT: image_format = 3; break;
        case VK_FORMAT_R16G16_SFLOAT: image_format = 4; break;
        case VK_FORMAT_R16G16B16A16_SFLOAT: image_format = 5; break;
        case VK_FORMAT_R16G16B16A16_UNORM: image_format = 6; break;
        case PACKED10_FORMAT: image_format = 7; break;
        case VK_FORMAT_R16G16B16A16_SNORM: image_format = 8; break;
        default: return false;
    }
    static std::map<VkFormat, bool> known;
    const auto [it, fresh] = known.try_emplace(format, false);
    if (fresh) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(vk->phys, format, &fp);
        it->second = fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
    }
    return it->second;
}

// The format of whole numbers that has a float format's bits, or none.
static VkFormat words_format(VkFormat f) {
    return f == VK_FORMAT_R32_SFLOAT || f == VK_FORMAT_R16G16_SFLOAT ? VK_FORMAT_R32_UINT
           : f == VK_FORMAT_R32G32_SFLOAT || f == VK_FORMAT_R16G16B16A16_SFLOAT ? VK_FORMAT_R32G32_UINT : VK_FORMAT_UNDEFINED;
}
bool xenos_renderer::make_image(u32 width, u32 height, VkFormat format, VkSampleCountFlagBits samples, VkImageUsageFlags usage,
                                image &out, u32 levels) {
    if (const auto pool = image_pool.find({width, height, format, samples, usage, levels}); pool != image_pool.end() && !pool->second.empty()) {
        out = pool->second.back();
        pool->second.pop_back();
        pooled_bytes -= out.bytes();
        ++images_reused;
        if (poison_of()) poison(out, levels);
        return true;
    }
    ++images_made;
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = format;
    ii.extent = {width, height, 1};
    ii.mipLevels = levels;
    ii.arrayLayers = 1;
    ii.samples = samples;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage | (poison_of() ? VkImageUsageFlags{VK_IMAGE_USAGE_TRANSFER_DST_BIT} : 0);
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    // A 2x depth target drawn with Xenos's sample positions (xenos_2x_places), which its
    // layout changes pass along (target_barrier).
    if (vk->sample_locations_2x && samples == VK_SAMPLE_COUNT_2_BIT && (usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))
        ii.flags |= VK_IMAGE_CREATE_SAMPLE_LOCATIONS_COMPATIBLE_DEPTH_BIT_EXT;
    // A decoded texture of floats is seen as whole numbers too (cached_decode::words).
    const VkFormat seen_as[2] = {format, words_format(format)};
    VkImageFormatListCreateInfo list{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    if (seen_as[1] != VK_FORMAT_UNDEFINED && (usage & VK_IMAGE_USAGE_STORAGE_BIT) && (usage & VK_IMAGE_USAGE_SAMPLED_BIT))
        list.viewFormatCount = 2, list.pViewFormats = seen_as, ii.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, ii.pNext = &list;
    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    if (sampled_memory && !(usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))) aci.pool = sampled_memory;
    VkResult r = vmaCreateImage(vk->allocator, &ii, &aci, &out.handle, &out.allocation, nullptr);
    if (r != VK_SUCCESS && aci.pool) { // (larger than a block, or of a type it has not)
        aci.pool = VK_NULL_HANDLE;
        r = vmaCreateImage(vk->allocator, &ii, &aci, &out.handle, &out.allocation, nullptr);
    }
    if (r != VK_SUCCESS) {
        char what[128];
        std::snprintf(what, sizeof what, "an image of %ux%u, format %d, %d samples, %u levels (usage %x)", width, height, static_cast<int>(format), static_cast<int>(samples), levels, usage);
        if (!make_room(what, r)) return false;
        r = vmaCreateImage(vk->allocator, &ii, &aci, &out.handle, &out.allocation, nullptr);
        if (r != VK_SUCCESS) return out = {}, false;
    }
    out.width = width;
    out.height = height;
    out.format = format;
    out.samples = samples;
    out.usage = usage;
    out.levels = levels;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = out.handle;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = {format != depth_format ? VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT}
                                                  : VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT},
                           0, levels, 0, 1};
    if (vkCreateImageView(device, &vi, nullptr, &out.view) != VK_SUCCESS) return false;
    if (usage & VK_IMAGE_USAGE_SAMPLED_BIT) viewed_images[out.view] = {vi};
    if (poison_of()) poison(out, levels);
    return true;
}

void xenos_renderer::destroy_view(VkImageView view) {
    if (const auto found = viewed_images.find(view); found != viewed_images.end()) {
        for (const auto &[order, v] : found->second.ordered) vkDestroyImageView(device, v, nullptr);
        if (!found->second.ordered.empty()) ordered_recent.fill({});
        viewed_images.erase(found);
    }
    vkDestroyImageView(device, view, nullptr);
}

VkImageView xenos_renderer::ordered_view(VkImageView view, u32 order) {
    if (order == ORDER_IDENTITY) return view;
    auto &recent = ordered_recent[(reinterpret_cast<u64>(view) >> 4 ^ reinterpret_cast<u64>(view) >> 12 ^ order) & (ordered_recent.size() - 1)];
    if (recent.of == view && recent.order == order) return recent.view;
    const auto found = viewed_images.find(view);
    if (found == viewed_images.end()) {
        report_unmodelled("xenos renderer", "a texture's view not known where its swizzle is needed: its own components");
        return view;
    }
    viewed &v = found->second;
    const auto have = std::ranges::find_if(v.ordered, [&](const auto &o) { return o.first == order; });
    VkImageView made = have != v.ordered.end() ? have->second : VK_NULL_HANDLE;
    if (!made) {
        VkImageViewCreateInfo vi = v.create;
        const VkComponentSwizzle own[4] = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A};
        const VkComponentSwizzle given[4] = {v.create.components.r, v.create.components.g, v.create.components.b, v.create.components.a};
        VkComponentSwizzle to[4];
        for (u32 i = 0; i < 4; ++i) {
            const u32 sel = (order >> (3 * i)) & 7;
            to[i] = sel > 3 ? (sel == 5 ? VK_COMPONENT_SWIZZLE_ONE : VK_COMPONENT_SWIZZLE_ZERO) : given[sel] == VK_COMPONENT_SWIZZLE_IDENTITY ? own[sel] : given[sel];
        }
        vi.components = {to[0], to[1], to[2], to[3]};
        if (vkCreateImageView(device, &vi, nullptr, &made) != VK_SUCCESS) {
            report_unmodelled("xenos renderer", "a texture's view in its swizzle's order could not be made: its own components");
            return view;
        }
        v.ordered.emplace_back(order, made);
    }
    recent = {view, made, order};
    return made;
}

void xenos_renderer::free_made(batch_resources &made) {
    for (VkImageView v : made.views) destroy_view(v);
    for (VkFramebuffer f : made.framebuffers) vkDestroyFramebuffer(device, f, nullptr);
    for (auto &b : made.buffers) free_buffer(b);
    free_slices(made);
    for (auto &i : made.images) free_image(i);
    made.views.clear();
    made.framebuffers.clear();
    made.buffers.clear();
    made.images.clear();
}

void xenos_renderer::free_image(image &i) {
    if (!i.handle) return;
    const size_t bytes = i.bytes();
    static const bool pool_mips = !(test_env("XBOX360_POOL_MIPS") && test_env("XBOX360_POOL_MIPS")[0] == '0'); // =0 (a test switch): none with mip levels
    if (i.view && i.width && (i.levels == 1 || pool_mips) && pool_room(bytes)) {
        pooled_bytes += bytes;
        i.pooled_at = ++pool_clock, i.pooled_in = batch_number;
        image_pool[{i.width, i.height, i.format, i.samples, i.usage, i.levels}].push_back(i);
    } else {
        if (i.view) destroy_view(i.view);
        vmaDestroyImage(vk->allocator, i.handle, i.allocation);
    }
    i = {};
}

// Threads that turn textures' bytes into the host's texels while the render thread records the batch that draws with them: each
// fills a staging buffer of its own, all of them done before the batch is submitted (finish, which works on them too).
// XBOX360_DECODE_THREADS=n (2 where the host has 8 threads or more, else none: the render thread does them as it comes to them).
struct xenos_renderer::texel_helpers {
    std::mutex lock;
    std::condition_variable work, idle;
    std::deque<std::function<void()>> queue;
    u32 running{};
    bool over{};
    std::vector<std::thread> threads;
    u64 jobs{};
    explicit texel_helpers(u32 n) {
        for (u32 i = 0; i < n; ++i)
            threads.emplace_back([this] {
                std::unique_lock held(lock);
                for (;;) {
                    work.wait(held, [&] { return over || !queue.empty(); });
                    if (over) return;
                    one(held);
                }
            });
    }
    ~texel_helpers() {
        {
            const std::lock_guard held(lock);
            over = true;
        }
        work.notify_all();
        for (auto &t : threads) t.join();
    }
    void one(std::unique_lock<std::mutex> &held) {
        const auto f = std::move(queue.front());
        queue.pop_front();
        ++running;
        held.unlock();
        f();
        held.lock();
        if (!--running && queue.empty()) idle.notify_all();
    }
    void put(std::function<void()> f) {
        if (threads.empty()) return f();
        {
            const std::lock_guard held(lock);
            queue.push_back(std::move(f));
            ++jobs;
        }
        work.notify_one();
    }
    bool busy() {
        const std::lock_guard held(lock);
        return running || !queue.empty();
    }
    void finish() {
        std::unique_lock held(lock);
        while (!queue.empty()) one(held);
        idle.wait(held, [&] { return !running && queue.empty(); });
    }
};

void xenos_renderer::drain_pools() {
    for (auto &[key, pool] : buffer_pool)
        for (auto &b : pool) vmaDestroyBuffer(vk->allocator, b.handle, b.allocation);
    buffer_pool.clear();
    for (auto &[key, pool] : image_pool)
        for (auto &i : pool) {
            if (i.view) destroy_view(i.view);
            vmaDestroyImage(vk->allocator, i.handle, i.allocation);
        }
    image_pool.clear();
    pooled_bytes = 0;
    if (releaser) releaser->finish();
}

bool xenos_renderer::releasing() const { return releaser && releaser->busy(); }

void xenos_renderer::release(std::vector<image> &&images, std::vector<buffer> &&buffers) {
    for (auto &i : images)
        if (i.view) destroy_view(i.view);
    if (!releaser) releaser = std::make_shared<texel_helpers>(1);
    releaser->put([allocator = vk->allocator, images = std::move(images), buffers = std::move(buffers)] {
        for (const auto &i : images) vmaDestroyImage(allocator, i.handle, i.allocation);
        for (const auto &b : buffers) vmaDestroyBuffer(allocator, b.handle, b.allocation);
    });
}

void xenos_renderer::trim_pools() {
    u32 left = POOL_TRIM_MOST;
    std::vector<image> images;
    std::vector<buffer> buffers;
    // (Each pool's longest pooled are its first.)
    const auto trim = [&](auto &pools, auto &out, auto &&bytes) {
        for (auto it = pools.begin(); it != pools.end() && left;) {
            auto &pool = it->second;
            size_t n = 0;
            for (; n < pool.size() && left && pool[n].pooled_in + pool_idle < batch_number; ++n, --left, ++pool_idled)
                pooled_bytes -= bytes(pool[n]), out.push_back(pool[n]);
            pool.erase(pool.begin(), pool.begin() + static_cast<std::ptrdiff_t>(n));
            it = pool.empty() ? pools.erase(it) : std::next(it);
        }
    };
    trim(image_pool, images, [](const image &i) { return i.bytes(); });
    trim(buffer_pool, buffers, [](const buffer &b) { return static_cast<size_t>(b.size); });
    if (!images.empty() || !buffers.empty()) release(std::move(images), std::move(buffers));
}

// A slice's size, up to the next at which VMA's allocator begins a list of free blocks (a 32nd of a power of two, at the
// most): any block of that list then fits, and the first is taken. With sizes between two, each slice asked for had the
// lists of an arena's leftovers walked, block by block, where none was large enough: a tenth of the render worker's time in
// Far Cry 3 on a Steam Deck. (All of them multiples of 16, so every free block begins at one.)
static VkDeviceSize slice_size(u32 bytes) {
    const u32 step = bytes < 1024 ? 16 : 1u << (std::bit_width(bytes) - 6);
    return (std::max<u32>(bytes, 4) + step - 1) & ~(step - 1);
}

bool xenos_renderer::make_slice(u32 bytes, kept_buffer &k) {
    if (bytes > ARENA_LARGEST) return false;
    VmaVirtualAllocationCreateInfo ai{};
    ai.size = slice_size(bytes);
    ai.alignment = 16;
    for (u32 pass = 0; pass < 2; ++pass) {
        for (u32 a = 0; a < vertex_arenas.size(); ++a) {
            VkDeviceSize offset = 0;
            VmaVirtualAllocation slice{};
            if (vmaVirtualAllocate(vertex_arenas[a].block, &ai, &slice, &offset) != VK_SUCCESS) continue;
            const buffer &arena = vertex_arenas[a].b;
            k.b = {arena.handle, arena.allocation, static_cast<u8 *>(arena.mapped) + offset, bytes, 0, 0};
            k.arena = static_cast<i32>(a);
            k.offset = static_cast<u32>(offset);
            k.slice = slice;
            ++slices_made;
            return true;
        }
        if (pass) break;
        // None has room: another arena.
        vertex_arena arena;
        if (!make_buffer(ARENA_BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, arena.b)) return false;
        VmaVirtualBlockCreateInfo bi{};
        bi.size = ARENA_BYTES;
        if (vmaCreateVirtualBlock(&bi, &arena.block) != VK_SUCCESS) {
            free_buffer(arena.b);
            return false;
        }
        vertex_arenas.push_back(arena);
    }
    return false;
}

bool xenos_renderer::slice_in(u32 arena, u32 bytes, u32 &offset, VmaVirtualAllocation &slice) {
    VmaVirtualAllocationCreateInfo ai{};
    ai.size = slice_size(bytes);
    ai.alignment = 16;
    VkDeviceSize at = 0;
    if (vmaVirtualAllocate(vertex_arenas[arena].block, &ai, &slice, &at) != VK_SUCCESS) return false;
    offset = static_cast<u32>(at);
    return true;
}

void xenos_renderer::free_slices(batch_resources &r) {
    for (const auto &[a, slice] : r.slices) vmaVirtualFree(vertex_arenas[a].block, slice);
    r.slices.clear();
}

bool xenos_renderer::setup(vk_context *context) {
    vk = context;
    device = vk->device;
    fences->given_up = [this](VkFence fence) { return fence_lost(fence); };
    {
        // A barrier over all memory to the host stage. MoltenVK applies it to every buffer and image the device holds, under
        // the lock their creation and destruction take (MVKDevice::applyMemoryBarrier), to have Metal synchronise the
        // managed-storage ones; on a GPU sharing the host's memory (every Apple Silicon Mac: its device type integrated)
        // each visit changes nothing (needsHostReadSync), and the walk was a quarter of the submit thread's busy time in
        // Red Dead Redemption's town with ~4,000 resources held. Left out there: the host reads a batch's results only
        // once its fence has signalled. Every other driver gets the barrier. XBOX360_HOST_BARRIERS=1 keeps it.
        VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
        vkGetPhysicalDeviceProperties2(vk->phys, &properties);
        const char *keep = test_env("XBOX360_HOST_BARRIERS");
        host_barriers = (keep && keep[0] == '1') || driver.driverID != VK_DRIVER_ID_MOLTENVK ||
                        properties.properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
        const char *early = test_env("XBOX360_EARLY_TESTS");
        tests_early = early ? early[0] != '0' : driver.driverID != VK_DRIVER_ID_MOLTENVK;
        // Mesa's RADV alone by itself: another driver may link as fast (NVIDIA's says so), but what a linked pipeline costs its GPU, and
        // that its pictures are the same, has been seen on RADV only. XBOX360_FAST_LINK=1: wherever the driver has it.
        const char *link = test_env("XBOX360_FAST_LINK");
        fast_linking = !vk->fast_link || (link ? link[0] == '0' : driver.driverID != VK_DRIVER_ID_MESA_RADV) ? 0 : link && link[0] == 'o' ? 2 : 1;
        const char *open = test_env("XBOX360_OPEN");
        open_states = fast_linking == 1 && general_mode() == 1 && vk->dynamic_topology ? static_cast<u8>(open && *open ? std::atoi(open) : 1) : 0;
        const char *layouts = test_env("XBOX360_OPEN_LAYOUT");
        open_layouts = open_states && !(layouts && layouts[0] == '0');
        // Where every pipeline is built whole (general_first, below): by itself on AMD's Windows driver alone, where its modules'
        // compile times and its pictures have been seen (Rise of the Tomb Raider). XBOX360_OPEN_LAYOUT=1 or 0.
        open_layouts_whole = layouts ? layouts[0] == '1' : driver.driverID == VK_DRIVER_ID_AMD_PROPRIETARY;
        const char *no_pixel = test_env("XBOX360_NO_PIXEL");
        no_pixel_stage = tests_early && (no_pixel ? no_pixel[0] != '0' : driver.driverID != VK_DRIVER_ID_MOLTENVK);
        // A view's picture of four 8:8:8:8 samples averaged is written as the host's own resolve averages them (xenos_resolve.comp):
        // AMD's Windows driver's, found by its results. Another's is not known: there such a resolve is carried into its surface
        // and resolved by the host. XBOX360_VIEW_AVERAGES=1 or 0.
        const char *averages = test_env("XBOX360_VIEW_AVERAGES");
        view_averages = averages ? averages[0] != '0' : driver.driverID == VK_DRIVER_ID_AMD_PROPRIETARY;
        const char *fill_pass = test_env("XBOX360_FILL_PASS");
        fill_in_pass = fill_pass ? fill_pass[0] != '0' : driver.driverID == VK_DRIVER_ID_AMD_PROPRIETARY;
        // Metal's compiles of a draw's pipeline measured 6 to 130 ms; AMD's on Windows 250 to 780 ms.
        const char *left_out_wait = test_env("XBOX360_LEFT_OUT_WAIT");
        left_out_wait_ms = left_out_wait ? static_cast<u32>(std::strtoul(left_out_wait, nullptr, 0)) : driver.driverID == VK_DRIVER_ID_MOLTENVK ? 250 : 1000;
        // AMD's driver, and a queue family besides ours: 2x depth is unpacked before it is read (target_barrier).
        // XBOX360_UNPACK_DEPTH=0: not.
        const char *unpack = test_env("XBOX360_UNPACK_DEPTH");
        u32 families = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(vk->phys, &families, nullptr);
        if (vk->sample_locations_2x && families > 1 && !(unpack && unpack[0] == '0') &&
            (driver.driverID == VK_DRIVER_ID_AMD_PROPRIETARY || driver.driverID == VK_DRIVER_ID_AMD_OPEN_SOURCE))
            unpack_family = vk->queue_family ? 0 : 1;
        // AMD's compiler on Windows takes most of a pipeline's build to inline and fold the helpers: 223 s of its time for Far
        // Cry 3's 793 pipelines, 152 s with these two. RADV's less too: a first start of Rise of the
        // Tomb Raider to its ridge on a Steam Deck, 186 s for 2,900 pipelines and 63 for the halves, 126 and 38 with them. MoltenVK gains nothing, and Metal's pictures change in a few last bits.
        // XBOX360_FETCH_PIECES, XBOX360_HELPER_COPIES=1 or 0: each on any driver.
        const char *in_pieces = test_env("XBOX360_FETCH_PIECES"), *copied = test_env("XBOX360_HELPER_COPIES");
        const bool gains = driver.driverID == VK_DRIVER_ID_AMD_PROPRIETARY || driver.driverID == VK_DRIVER_ID_MESA_RADV;
        fetch_pieces = in_pieces ? in_pieces[0] != '0' : gains;
        helper_copies = copied ? copied[0] != '0' : gains;
        // A point-sampled read between two texels (fetch_nudge): NVIDIA's and Intel's GPUs take the other one. Seen with both
        // makers' drivers for Windows; Mesa's for the same chips are taken in unseen, as it is the chip that rounds.
        // XBOX360_NUDGE=1 or 0: on any driver.
        const char *nudge = test_env("XBOX360_NUDGE");
        const auto is = [&](std::initializer_list<VkDriverId> ids) { return std::find(ids.begin(), ids.end(), driver.driverID) != ids.end(); };
        nudged_reads = !fetch_pieces && (nudge ? nudge[0] != '0'
                                               : is({VK_DRIVER_ID_NVIDIA_PROPRIETARY, VK_DRIVER_ID_MESA_NVK, VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA}));
    }
    const std::span<const u32> pixel_skeleton = nudged_reads   ? std::span<const u32>(xenos_fs_nudged_spv)
                                                : fetch_pieces ? std::span<const u32>(xenos_fs_pieces_spv) : std::span<const u32>(xenos_fs_spv),
                               depth_skeleton = nudged_reads   ? std::span<const u32>(xenos_fs_depth_nudged_spv)
                                                : fetch_pieces ? std::span<const u32>(xenos_fs_depth_pieces_spv) : std::span<const u32>(xenos_fs_depth_spv),
                               rounded_skeleton = nudged_reads ? std::span<const u32>(xenos_fs_rounded_nudged_spv) : std::span<const u32>(xenos_fs_rounded_spv);
    texture_bindings = std::min({TEXTURE_BINDINGS, vk->props.limits.maxPerStageDescriptorSamplers, vk->props.limits.maxPerStageDescriptorSampledImages});
    // XBOX360_TEXTURE_BINDINGS=n (a test's): as on a device that takes n.
    if (const char *n = test_env("XBOX360_TEXTURE_BINDINGS")) texture_bindings = std::clamp<u32>(static_cast<u32>(std::strtoul(n, nullptr, 0)), 1, texture_bindings);
    vertex_generator.emplace(with_textures(xenos_vs_spv), false, false, helper_copies);
    rectangle_generator.emplace(with_textures(xenos_vs_rectangles_spv), false, false, helper_copies);
    pixel_generator.emplace(with_textures(pixel_skeleton), true, false, helper_copies);
    depth_pixel_generator.emplace(with_textures(depth_skeleton), true, false, helper_copies);
    rounded_pixel_generator.emplace(with_textures(rounded_skeleton), true, false, helper_copies);
    export_generator.emplace(with_textures(xenos_export_spv), false, true, helper_copies);
    if (!export_generator->usable()) {
        std::fprintf(stderr, "xenos renderer: the memory export skeleton is not usable\n");
        return false;
    }
    if (!vertex_generator->usable() || !rectangle_generator->usable() || !pixel_generator->usable() || !depth_pixel_generator->usable() ||
        !depth_pixel_generator->depth_output() || !rounded_pixel_generator->usable() || !rounded_pixel_generator->depth_output()) {
        std::fprintf(stderr, "xenos renderer: the shader skeletons lack what the translator needs\n");
        return false;
    }
    VkDescriptorSetLayoutBinding bindings[2]{};
    // The vertex memory: a pixel shader's vertex fetches read it too.
    bindings[0] = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    // The constants block: a dynamic offset into a buffer of many draws' blocks (draw_set_of, in draw).
    bindings[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 2;
    li.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(device, &li, nullptr, &set_layout) != VK_SUCCESS) return false;
    const VkDescriptorSetLayoutBinding texture_binding{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, texture_bindings,
                                                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    li.bindingCount = 1;
    li.pBindings = &texture_binding;
    if (vkCreateDescriptorSetLayout(device, &li, nullptr, &texture_set_layout) != VK_SUCCESS) return false;
    const VkDescriptorSetLayout draw_sets[2] = {set_layout, texture_set_layout};
    VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(push_block)};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 2;
    pli.pSetLayouts = draw_sets;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &range;
    if (vkCreatePipelineLayout(device, &pli, nullptr, &layout) != VK_SUCCESS) return false;
    if (interp_mode && !interp_setup()) {
        report_unmodelled("xenos renderer", "the shader interpreter could not be set up: a draw whose pipeline is being built is left out");
        interp_teardown();
        interp_mode = 0;
    }
    general_first = interp_mode && !fast_linking && general_mode() == 1 && !(test_env("XBOX360_GENERAL_FIRST") && test_env("XBOX360_GENERAL_FIRST")[0] == '0');
    general_always = general_first && !(test_env("XBOX360_GENERAL_ALWAYS") && test_env("XBOX360_GENERAL_ALWAYS")[0] == '0');
    inputs_kept = general_first && !(test_env("XBOX360_INPUTS_KEPT") && test_env("XBOX360_INPUTS_KEPT")[0] == '0');
    general_open = inputs_kept && !fast_linking && vk->dynamic_topology && !(test_env("XBOX360_GENERAL_OPEN") && test_env("XBOX360_GENERAL_OPEN")[0] == '0');
    general_mode_kept = vk->depth_clamp ? 8 : 0x18;
    general_keeps = general_first && tests_early && !(test_env("XBOX360_GENERAL_EARLY") && test_env("XBOX360_GENERAL_EARLY")[0] == '0') ? EARLY_TESTS : 0;
    // There a pair's general variant takes its vertex program's open layout as well (general_at): one module for all the layouts
    // the game binds that program with, compiled from the program as it is on the game's disc or in its memory, before its draw
    // (warm_ahead). Without it a module for each layout, compiled at its first draw.
    if (general_first && open_layouts_whole) open_layouts = true;
    open_rectangles = general_first && open_layouts && !open_states && test_env("XBOX360_OPEN_RECTANGLES") && test_env("XBOX360_OPEN_RECTANGLES")[0] == '1';
    open_mixed = open_states == 1 && interp_mode == 1 && interp_layout && interp_vs[xenos_interpreter::ANY] && [] {
        const char *e = test_env("XBOX360_MIXED");
        return !e || *e != '0';
    }();
    general_mixed = general_open && interp_mode == 1 && interp_dynamic && interp_layout && interp_vs[xenos_interpreter::ANY] && interp_vs_rectangles &&
                    !(test_env("XBOX360_GENERAL_MIXED") && test_env("XBOX360_GENERAL_MIXED")[0] == '0');
    // The compute passes over resolve destinations' GPU copies: storage buffers only.
    const auto compute = [&](const u32 *code, size_t code_bytes, u32 buffers, u32 push_bytes, VkDescriptorSetLayout &set_out,
                             VkPipelineLayout &layout_out, VkPipeline &pipeline_out) {
        VkDescriptorSetLayoutBinding b[4]{};
        for (u32 i = 0; i < buffers; ++i) b[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo sli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sli.bindingCount = buffers;
        sli.pBindings = b;
        if (vkCreateDescriptorSetLayout(device, &sli, nullptr, &set_out) != VK_SUCCESS) return false;
        const VkPushConstantRange r{VK_SHADER_STAGE_COMPUTE_BIT, 0, push_bytes};
        VkPipelineLayoutCreateInfo cli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        cli.setLayoutCount = 1;
        cli.pSetLayouts = &set_out;
        cli.pushConstantRangeCount = 1;
        cli.pPushConstantRanges = &r;
        if (vkCreatePipelineLayout(device, &cli, nullptr, &layout_out) != VK_SUCCESS) return false;
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = code_bytes;
        mi.pCode = code;
        VkShaderModule module{};
        if (vkCreateShaderModule(device, &mi, nullptr, &module) != VK_SUCCESS) return false;
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
        ci.layout = layout_out;
        const bool ok = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipeline_out) == VK_SUCCESS && pipeline_out;
        vkDestroyShaderModule(device, module, nullptr);
        return ok;
    };
    if (!compute(xenos_resolve_spv, sizeof xenos_resolve_spv, 3, sizeof(resolve_push), resolve_set_layout, resolve_layout, resolve_pipeline) ||
        !compute(xenos_untile_spv, sizeof xenos_untile_spv, 2, sizeof(untile_push), untile_set_layout, untile_layout, untile_pipeline)) {
        std::fprintf(stderr, "xenos renderer: the resolve copies' compute pipelines could not be made\n");
        return false;
    }
    {
        // Memory exports' layout (their pipelines made per shader: export_pipeline).
        VkDescriptorSetLayoutBinding b[4]{};
        for (u32 i = 0; i < 4; ++i) b[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo sli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sli.bindingCount = 4;
        sli.pBindings = b;
        const VkPushConstantRange r{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(export_push)};
        const VkDescriptorSetLayoutBinding sampled{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, texture_bindings, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo tli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        tli.bindingCount = 1;
        tli.pBindings = &sampled;
        VkPipelineLayoutCreateInfo cli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        VkDescriptorSetLayout export_sets[2]{};
        cli.setLayoutCount = 2;
        cli.pSetLayouts = export_sets;
        cli.pushConstantRangeCount = 1;
        cli.pPushConstantRanges = &r;
        if (vkCreateDescriptorSetLayout(device, &sli, nullptr, &export_set_layout) != VK_SUCCESS ||
            vkCreateDescriptorSetLayout(device, &tli, nullptr, &export_texture_set_layout) != VK_SUCCESS ||
            (export_sets[0] = export_set_layout, export_sets[1] = export_texture_set_layout, false) ||
            vkCreatePipelineLayout(device, &cli, nullptr, &export_layout) != VK_SUCCESS) {
            std::fprintf(stderr, "xenos renderer: the memory exports' pipeline layout could not be made\n");
            return false;
        }
    }
    // Occlusion query blocks written by the GPU where guest RAM can be imported (import_ram, at the
    // first batch that writes one), with XBOX360_ZPD_ON_GPU=1. Else at retirement, by settle_samples.
    if (!compute(xenos_lay_spv, sizeof xenos_lay_spv, 3, sizeof(lay_push), lay_set_layout, lay_layout, lay_pipeline)) {
        std::fprintf(stderr, "xenos renderer: the exported constants' compute pipeline could not be made\n");
        return false;
    }
    if (!compute(xenos_zpd_spv, sizeof xenos_zpd_spv, 4, sizeof(zpd_push), zpd_set_layout, zpd_layout, zpd_pipeline)) {
        std::fprintf(stderr, "xenos renderer: the query blocks' compute pipeline could not be made\n");
        return false;
    }
    counts_on_gpu = vk->external_memory_host && test_env("XBOX360_ZPD_ON_GPU") && test_env("XBOX360_ZPD_ON_GPU")[0] == '1';
    zpd_verify = test_env("XBOX360_ZPD_VERIFY") != nullptr;
    {
        // A multisampled depth target's resolve: its depth and stencil (sampled), the readback buffers.
        VkDescriptorSetLayoutBinding b[4]{};
        b[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        b[1] = {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        b[2] = {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        b[3] = {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo sli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sli.bindingCount = 4;
        sli.pBindings = b;
        const VkPushConstantRange r{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(depth_sample_push)};
        VkPipelineLayoutCreateInfo cli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        cli.setLayoutCount = 1;
        cli.pSetLayouts = &depth_sample_set_layout;
        cli.pushConstantRangeCount = 1;
        cli.pPushConstantRanges = &r;
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = sizeof xenos_depth_sample_spv;
        mi.pCode = xenos_depth_sample_spv;
        VkShaderModule module{};
        bool ok = vkCreateDescriptorSetLayout(device, &sli, nullptr, &depth_sample_set_layout) == VK_SUCCESS &&
                  vkCreatePipelineLayout(device, &cli, nullptr, &depth_sample_layout) == VK_SUCCESS &&
                  vkCreateShaderModule(device, &mi, nullptr, &module) == VK_SUCCESS;
        if (ok) {
            VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
            ci.layout = depth_sample_layout;
            ok = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &depth_sample_pipeline) == VK_SUCCESS && depth_sample_pipeline;
        }
        if (module) vkDestroyShaderModule(device, module, nullptr);
        if (!ok) {
            std::fprintf(stderr, "xenos renderer: the multisampled depth resolve's compute pipeline could not be made\n");
            return false;
        }
    }
    {
        // The same conversions with an image at one end (direct_resolves, direct_decodes): a pipeline for each kind of
        // target under one layout (the target, its stencil, the copy), and one for textures (the copy, the image).
        const auto off = [](const char *name) { return test_env(name) && test_env(name)[0] == '0'; };
        const auto direct = [&](std::initializer_list<VkDescriptorType> types, u32 push_bytes, VkDescriptorSetLayout &set_out, VkPipelineLayout &layout_out,
                                std::initializer_list<std::pair<const u32 *, size_t>> codes, VkPipeline *pipelines_out) {
            VkDescriptorSetLayoutBinding b[4]{};
            u32 n = 0;
            for (const VkDescriptorType type : types) b[n] = {n, type, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}, ++n;
            VkDescriptorSetLayoutCreateInfo sli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            sli.bindingCount = n;
            sli.pBindings = b;
            const VkPushConstantRange r{VK_SHADER_STAGE_COMPUTE_BIT, 0, push_bytes};
            VkPipelineLayoutCreateInfo cli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            cli.setLayoutCount = 1;
            cli.pSetLayouts = &set_out;
            cli.pushConstantRangeCount = 1;
            cli.pPushConstantRanges = &r;
            if (vkCreateDescriptorSetLayout(device, &sli, nullptr, &set_out) != VK_SUCCESS || vkCreatePipelineLayout(device, &cli, nullptr, &layout_out) != VK_SUCCESS)
                return false;
            for (const auto &[code, bytes] : codes) {
                VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                mi.codeSize = bytes;
                mi.pCode = code;
                VkShaderModule module{};
                if (vkCreateShaderModule(device, &mi, nullptr, &module) != VK_SUCCESS) return false;
                VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
                ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
                ci.layout = layout_out;
                const bool ok = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, pipelines_out) == VK_SUCCESS && *pipelines_out;
                ++pipelines_out;
                vkDestroyShaderModule(device, module, nullptr);
                if (!ok) return false;
            }
            return true;
        };
        constexpr VkDescriptorType SAMPLED = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, BUFFER = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        direct_resolves = !off("XBOX360_DIRECT_RESOLVES") &&
                          direct({SAMPLED, SAMPLED, BUFFER}, sizeof(resolve_push), resolve_direct_set_layout, resolve_direct_layout,
                                 {{xenos_resolve_1_spv, sizeof xenos_resolve_1_spv}, {xenos_resolve_2_spv, sizeof xenos_resolve_2_spv},
                                  {xenos_resolve_3_spv, sizeof xenos_resolve_3_spv}, {xenos_resolve_4_spv, sizeof xenos_resolve_4_spv}},
                                 resolve_direct_pipelines.data());
        const auto stored = [&](VkFormat f) {
            VkFormatProperties fp{};
            vkGetPhysicalDeviceFormatProperties(vk->phys, f, &fp);
            return (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
        };
        resolve_views = !off("XBOX360_RESOLVE_VIEWS");
        averaged_from_picture = test_env("XBOX360_AVERAGED_FROM_PICTURE") && test_env("XBOX360_AVERAGED_FROM_PICTURE")[0] == '1';
        view_pictures = resolve_views && !off("XBOX360_VIEW_PICTURES") && direct_resolves && vk->storage_write_any_format && stored(TARGET_FORMAT) && stored(PACKED10_FORMAT) &&
                        direct({SAMPLED, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, sizeof(resolve_push), view_picture_set_layout, view_picture_layout,
                               {{xenos_resolve_8_spv, sizeof xenos_resolve_8_spv}, {xenos_resolve_9_spv, sizeof xenos_resolve_9_spv}}, view_picture_pipelines.data());
        direct_decodes = !off("XBOX360_DIRECT_DECODES") && vk->storage_write_any_format &&
                         direct({BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, sizeof(untile_push), untile_direct_set_layout, untile_direct_layout,
                                {{xenos_untile_1_spv, sizeof xenos_untile_1_spv}}, &untile_direct_pipeline);
        decoded_resolves = direct_resolves && direct_decodes && !off("XBOX360_DECODED_RESOLVES") &&
                           direct({SAMPLED, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, sizeof(resolve_texture_push), resolve_texture_set_layout, resolve_texture_layout,
                                  {{xenos_resolve_10_spv, sizeof xenos_resolve_10_spv}, {xenos_resolve_11_spv, sizeof xenos_resolve_11_spv},
                                   {xenos_resolve_14_spv, sizeof xenos_resolve_14_spv}, {xenos_resolve_15_spv, sizeof xenos_resolve_15_spv}},
                                  resolve_texture_pipelines.data()) &&
                           direct({SAMPLED, SAMPLED, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, sizeof(resolve_texture_push), depth_texture_set_layout,
                                  depth_texture_layout, {{xenos_resolve_12_spv, sizeof xenos_resolve_12_spv}, {xenos_resolve_13_spv, sizeof xenos_resolve_13_spv}},
                                  depth_texture_pipelines.data());
        if (decoded_resolves) {
            VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            mi.codeSize = sizeof xenos_words_spv, mi.pCode = xenos_words_spv;
            VkShaderModule module{};
            VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            ci.layout = resolve_direct_layout;
            if (vkCreateShaderModule(device, &mi, nullptr, &module) != VK_SUCCESS) return false;
            ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
            const bool ok = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &words_pipeline) == VK_SUCCESS && words_pipeline;
            vkDestroyShaderModule(device, module, nullptr);
            if (!ok) return false;
        }
        decoded_check = decoded_resolves && test_env("XBOX360_DECODED_RESOLVES") && test_env("XBOX360_DECODED_RESOLVES")[0] == '2';
        // A depth resolve's conversion that writes its picture too (the command processor asks for one whatever the
        // path here: all three are needed).
        if (!direct({SAMPLED, SAMPLED, BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, sizeof(resolve_push), resolve_picture_set_layout, resolve_picture_layout,
                    {{xenos_resolve_6_spv, sizeof xenos_resolve_6_spv}, {xenos_resolve_7_spv, sizeof xenos_resolve_7_spv}}, resolve_picture_pipelines.data()) ||
            !direct({BUFFER, BUFFER, BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, sizeof(resolve_push), resolve_buffers_picture_set_layout,
                    resolve_buffers_picture_layout, {{xenos_resolve_5_spv, sizeof xenos_resolve_5_spv}}, &resolve_buffers_picture_pipeline)) {
            std::fprintf(stderr, "xenos renderer: a depth resolve's picture pipelines could not be made\n");
            return false;
        }
    }
    {
        // A multisampled colour target's one-sample resolve: the target (sampled), the buffer.
        VkDescriptorSetLayoutBinding b[2]{};
        b[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        b[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo sli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sli.bindingCount = 2;
        sli.pBindings = b;
        const VkPushConstantRange r{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(colour_sample_push)};
        VkPipelineLayoutCreateInfo cli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        cli.setLayoutCount = 1;
        cli.pSetLayouts = &colour_sample_set_layout;
        cli.pushConstantRangeCount = 1;
        cli.pPushConstantRanges = &r;
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = sizeof xenos_colour_sample_spv;
        mi.pCode = xenos_colour_sample_spv;
        VkShaderModule module{};
        bool ok = vkCreateDescriptorSetLayout(device, &sli, nullptr, &colour_sample_set_layout) == VK_SUCCESS &&
                  vkCreatePipelineLayout(device, &cli, nullptr, &colour_sample_layout) == VK_SUCCESS &&
                  vkCreateShaderModule(device, &mi, nullptr, &module) == VK_SUCCESS;
        if (ok) {
            VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
            ci.layout = colour_sample_layout;
            ok = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &colour_sample_pipeline) == VK_SUCCESS && colour_sample_pipeline;
        }
        if (module) vkDestroyShaderModule(device, module, nullptr);
        if (!ok) {
            std::fprintf(stderr, "xenos renderer: the multisampled colour resolve's compute pipeline could not be made\n");
            return false;
        }
    }
    {
        // EDRAM copies by drawing: the source's image (its depth), its stencil, the regions.
        VkDescriptorSetLayoutBinding b[3]{};
        b[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        b[1] = {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        b[2] = {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo sli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sli.bindingCount = 3;
        sli.pBindings = b;
        const VkPushConstantRange r[2] = {{VK_SHADER_STAGE_VERTEX_BIT, 0, 2 * sizeof(float)}, {VK_SHADER_STAGE_FRAGMENT_BIT, 2 * sizeof(float), sizeof(i32)}};
        VkPipelineLayoutCreateInfo cli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        cli.setLayoutCount = 1;
        cli.pSetLayouts = &copy_set_layout;
        cli.pushConstantRangeCount = 2;
        cli.pPushConstantRanges = r;
        // XBOX360_STENCIL_BY_BITS=1 (a test's): as on a device whose shaders cannot write the stencil.
        stencil_by_bits = !vk->stencil_export || (test_env("XBOX360_STENCIL_BY_BITS") && test_env("XBOX360_STENCIL_BY_BITS")[0] == '1');
        if (stencil_by_bits) std::fprintf(stderr, "[xenos renderer] copies into depth targets draw their stencil bit by bit (%s)\n", vk->stencil_export ? "XBOX360_STENCIL_BY_BITS" : "no shader stencil export here");
        // The vertex stage, then the fragment stage's variants by kind * 4 + MSAA * 2 + source MSAA; kinds 4 and 5 are 1 and 3 by bits.
        const std::array<std::span<const u32>, 25> code{std::span<const u32>(xenos_edram_copy_vs_spv), std::span<const u32>(xenos_edram_copy_d0m0s0_spv), std::span<const u32>(xenos_edram_copy_d0m0s1_spv), std::span<const u32>(xenos_edram_copy_d0m1s0_spv), std::span<const u32>(xenos_edram_copy_d0m1s1_spv), std::span<const u32>(xenos_edram_copy_d1m0s0_spv), std::span<const u32>(xenos_edram_copy_d1m0s1_spv), std::span<const u32>(xenos_edram_copy_d1m1s0_spv), std::span<const u32>(xenos_edram_copy_d1m1s1_spv), std::span<const u32>(xenos_edram_copy_d2m0s0_spv), std::span<const u32>(xenos_edram_copy_d2m0s1_spv), std::span<const u32>(xenos_edram_copy_d2m1s0_spv), std::span<const u32>(xenos_edram_copy_d2m1s1_spv), std::span<const u32>(xenos_edram_copy_d3m0s0_spv), std::span<const u32>(xenos_edram_copy_d3m0s1_spv), std::span<const u32>(xenos_edram_copy_d3m1s0_spv), std::span<const u32>(xenos_edram_copy_d3m1s1_spv), std::span<const u32>(xenos_edram_copy_d5m0s0_spv), std::span<const u32>(xenos_edram_copy_d5m0s1_spv), std::span<const u32>(xenos_edram_copy_d5m1s0_spv), std::span<const u32>(xenos_edram_copy_d5m1s1_spv), std::span<const u32>(xenos_edram_copy_d7m0s0_spv), std::span<const u32>(xenos_edram_copy_d7m0s1_spv), std::span<const u32>(xenos_edram_copy_d7m1s0_spv), std::span<const u32>(xenos_edram_copy_d7m1s1_spv)};
        bool ok = vkCreateDescriptorSetLayout(device, &sli, nullptr, &copy_set_layout) == VK_SUCCESS &&
                  vkCreatePipelineLayout(device, &cli, nullptr, &copy_layout) == VK_SUCCESS;
        for (size_t i = 0; i < code.size() && ok; ++i) {
            // (Kinds 1 and 3 write the stencil: not made where the device cannot, NVIDIA's say; 4 and 5 in their place.)
            if (const size_t kind = i ? (i - 1) / 4 : 0; !vk->stencil_export && (kind == 1 || kind == 3)) continue;
            VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            mi.codeSize = code[i].size_bytes();
            mi.pCode = code[i].data();
            ok = vkCreateShaderModule(device, &mi, nullptr, &copy_modules[i]) == VK_SUCCESS;
        }
        if (!ok) {
            std::fprintf(stderr, "xenos renderer: the EDRAM copies' shaders could not be made\n");
            return false;
        }
    }

    // Depth and stencil: 32-bit float depth where the device has it (Xenos's 24-bit depth fits), else
    // 24-bit.
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(vk->phys, VK_FORMAT_D32_SFLOAT_S8_UINT, &fp);
    encoded_readback = !test_env("XBOX360_RESOLVE_ON_CPU");
    if (const char *mb = test_env("XBOX360_DECODE_CACHE_MB")) decode_cache_budget = std::strtoull(mb, nullptr, 10) << 20;
    if (const char *lazy = test_env("XBOX360_LAZY_ENCODE")) lazy_encodes = lazy[0] != '0';
    verify_encode = test_env("XBOX360_VERIFY_ENCODE") != nullptr;
    // (The debugging aids that read the decoded texels want them decoded.)
    block_textures = vk->texture_compression_bc && !(test_env("XBOX360_BC_TEXTURES") && test_env("XBOX360_BC_TEXTURES")[0] == '0') &&
                     !test_env("XBOX360_TEXTURE_DUMP") && !test_env("XBOX360_MIP_CHECK");
    for (u32 n = 1; n < 6 && block_textures; ++n) {
        VkFormatProperties fp_bc{};
        vkGetPhysicalDeviceFormatProperties(vk->phys, BLOCK_FORMATS[n], &fp_bc);
        const VkFormatFeatureFlags all = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        block_textures = (fp_bc.optimalTilingFeatures & all) == all;
    }
    if (vk->props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU && !(test_env("XBOX360_IMAGES_LARGE_HEAP") && test_env("XBOX360_IMAGES_LARGE_HEAP")[0] == '0')) {
        const VkPhysicalDeviceMemoryProperties *m = nullptr;
        vmaGetMemoryProperties(vk->allocator, &m);
        VkDeviceSize local = 0;
        u32 largest = 0;
        for (u32 h = 0; h < m->memoryHeapCount; ++h) {
            if (m->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) local = std::max(local, m->memoryHeaps[h].size);
            if (m->memoryHeaps[h].size > m->memoryHeaps[largest].size) largest = h;
        }
        if (local < (VkDeviceSize{1} << 30) && m->memoryHeaps[largest].size > local) {
            u32 types = 0;
            for (u32 t = 0; t < m->memoryTypeCount; ++t)
                if (m->memoryTypes[t].heapIndex == largest) types |= 1u << t;
            VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ii.imageType = VK_IMAGE_TYPE_2D, ii.format = VK_FORMAT_R8G8B8A8_UNORM, ii.extent = {64, 64, 1}, ii.mipLevels = ii.arrayLayers = 1;
            ii.samples = VK_SAMPLE_COUNT_1_BIT, ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            VmaAllocationCreateInfo aci{};
            aci.usage = VMA_MEMORY_USAGE_AUTO, aci.memoryTypeBits = types;
            VmaPoolCreateInfo pool{};
            pool.blockSize = VkDeviceSize{32} << 20;
            if (vmaFindMemoryTypeIndexForImageInfo(vk->allocator, &ii, &aci, &pool.memoryTypeIndex) != VK_SUCCESS ||
                vmaCreatePool(vk->allocator, &pool, &sampled_memory) != VK_SUCCESS)
                sampled_memory = VK_NULL_HANDLE;
            else
                std::fprintf(stderr, "[xenos renderer] the device's own heap is %llu MB: sampled images in blocks of 32 MB in heap %u (%llu MB), memory type %u\n",
                             static_cast<unsigned long long>(local >> 20), largest, static_cast<unsigned long long>(m->memoryHeaps[largest].size >> 20), pool.memoryTypeIndex);
        }
    }
    pool_log = test_env("XBOX360_POOL_LOG") != nullptr;
    depth_format = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) ? VK_FORMAT_D32_SFLOAT_S8_UINT
                                                                                               : VK_FORMAT_D24_UNORM_S8_UINT;
    for (u32 msaa = 0; msaa < 3; ++msaa)
        if (!pass_for(TARGET_FORMAT, msaa)) return false;

    // (A memory export's set holds four buffers, a draw's two.)
    VkDescriptorPoolSize sizes[4] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4 * MAX_COMMANDS + 3 * COMPUTE_SETS + COPY_SETS},
                                     {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, texture_bindings * MAX_COMMANDS + 2 * COPY_SETS + 2 * MAX_COMMANDS},
                                     {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, COMPUTE_SETS},
                                     {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, MAX_COMMANDS}};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = 2 * MAX_COMMANDS + COMPUTE_SETS + COPY_SETS;
    dpi.poolSizeCount = 4;
    dpi.pPoolSizes = sizes;
    {
        // The fixed-point targets' host format (color_format): 32-bit floats where they blend and take
        // 2x and 4x multisampling.
        VkImageFormatProperties ip{};
        const VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        fixed_as_float32 = blendable(VK_FORMAT_R32G32B32A32_SFLOAT) &&
                           vkGetPhysicalDeviceImageFormatProperties(vk->phys, VK_FORMAT_R32G32B32A32_SFLOAT, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                                                                    usage, 0, &ip) == VK_SUCCESS &&
                           (ip.sampleCounts & (VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT)) == (VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT);
        // 8:8:8:8 gamma targets' (gamma_as_linear): 16-bit normalised where those blend and take 2x and 4x.
        gamma_as_linear = !test_env("XBOX360_GAMMA_AS_BYTES") && blendable(VK_FORMAT_R16G16B16A16_UNORM) &&
                          vkGetPhysicalDeviceImageFormatProperties(vk->phys, VK_FORMAT_R16G16B16A16_UNORM, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                                                                   usage, 0, &ip) == VK_SUCCESS &&
                          (ip.sampleCounts & (VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT)) == (VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT);
        if (!gamma_as_linear)
            report_unmodelled("xenos renderer", "8:8:8:8 gamma targets held as their encoded bytes: blended as encoded, not in linear space");
        if (!fixed_as_float32)
            report_unmodelled("xenos renderer", "16:16 and 16:16:16:16 fixed-point targets as half floats (steps of 1/32 near 32): the device "
                                                "cannot blend or multisample 32-bit float targets");
    }
    {
        VkCommandPoolCreateInfo ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        ci.queueFamilyIndex = vk->queue_family;
        if (vkCreateCommandPool(device, &ci, nullptr, &batch_pool) != VK_SUCCESS) return false;
    }
    for (auto &slot : slots) {
        if (vkCreateDescriptorPool(device, &dpi, nullptr, &slot.pool) != VK_SUCCESS) return false;
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = batch_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(device, &ai, &slot.cb) != VK_SUCCESS) return false;
        ai.commandBufferCount = in_flight::MORE;
        if (vkAllocateCommandBuffers(device, &ai, slot.more.data()) != VK_SUCCESS) return false;
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateFence(device, &fi, nullptr, &slot.fence) != VK_SUCCESS) return false;
    }
    {
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateFence(device, &fi, nullptr, &idle_fence) != VK_SUCCESS) return false;
        for (VkFence &f : part_fences)
            if (vkCreateFence(device, &fi, nullptr, &f) != VK_SUCCESS) return false;
    }

    // The image every unused texture binding shows, and the buffer a draw with no vertex fetch binds.
    if (!make_image(1, 1, TARGET_FORMAT, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                    dummy_texture))
        return false;
    if (!make_buffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummy_vertices)) return false;
    std::memset(dummy_vertices.mapped, 0, 16);
    VkCommandBuffer cb = vk->begin_oneshot();
    image_barrier(cb, dummy_texture.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                  VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    const VkClearColorValue black{};
    const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cb, dummy_texture.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);
    image_barrier(cb, dummy_texture.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                  SAMPLING_STAGES);
    end_oneshot(cb);
    translator_stamp = xenos_shader_generator::build_stamp();
    open_pack();
    submit_start();
    return true;
}

void xenos_renderer::census_pass(u32 kind, VkExtent2D extent, const target *const *attachments, u32 count) {
    static const bool on = test_env("XBOX360_PASS_CENSUS") != nullptr;
    if (!on) return;
    static std::array<u64, 3> passes{}, bytes{};
    static std::map<std::pair<u32, u32>, u64> sizes; // draws' framebuffers by extent
    static u64 last_batch = 0;
    u64 b = 0;
    for (u32 i = 0; i < count; ++i) {
        const target *t = attachments[i];
        if (!t) continue;
        const u64 bpp = t->depth ? (depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT ? 5 : 4)
                        : t->img.format == VK_FORMAT_R32G32B32A32_SFLOAT ? 16 : t->img.format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
        b += u64{extent.width} * extent.height * bpp * static_cast<u64>(t->samples);
    }
    ++passes[kind];
    bytes[kind] += b;
    if (kind == 2) ++sizes[{extent.width, extent.height}];
    if (batch_number >= last_batch + 600) {
        last_batch = batch_number;
        std::fprintf(stderr, "[xenos passes] the last 600 batches: EDRAM copies %llu (%.0f MB), clears %llu (%.0f MB), draws %llu (%.0f MB); draws' extents:",
                     static_cast<unsigned long long>(passes[0]), bytes[0] / 1e6, static_cast<unsigned long long>(passes[1]), bytes[1] / 1e6,
                     static_cast<unsigned long long>(passes[2]), bytes[2] / 1e6);
        for (const auto &[e, n] : sizes) std::fprintf(stderr, " %ux%u:%llu", e.first, e.second, static_cast<unsigned long long>(n));
        std::fprintf(stderr, "\n");
        passes.fill(0);
        bytes.fill(0);
        sizes.clear();
    }
}

void xenos_renderer::submit_start() {
    const char *on = test_env("XBOX360_SUBMIT_THREAD");
    if ((on && on[0] == '0') || submits) return;
    submits = std::make_unique<submitter>();
    submitter &s = *submits;
    const VkQueue queue = vk->queue;
    if (const char *r = test_env("XBOX360_RECORD_THREAD"); !r || r[0] != '0') {
        recorder = std::make_unique<command_recorder>();
        recorder->hand_context = &s;
        recorder->hand = [](void *context, VkCommandBuffer cb, const command_recorder::chunk *c) {
            submitter &to = *static_cast<submitter *>(context);
            {
                const std::lock_guard held(to.lock);
                to.queue.push_back({cb, VK_NULL_HANDLE, c, {}, {}});
            }
            to.wake.notify_one();
        };
        if (!command_recording::add(recorder.get())) recorder.reset();
    }
    s.thread = std::thread([this, &s, queue] {
#if defined(__APPLE__)
        pthread_setname_np("xenos-submit");
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#elif defined(__linux__)
        pthread_setname_np(pthread_self(), "xenos-submit");
#endif
        std::unique_lock held(s.lock);
        for (;;) {
            s.wake.wait(held, [&s] { return s.stop || !s.queue.empty(); });
            if (s.queue.empty()) return;
            submitter::item next = std::move(s.queue.front());
            s.queue.pop_front();
            s.busy = true;
            held.unlock();
            if (next.run) {
                command_recorder::run(next.cb, *next.run);
                held.lock();
                s.busy = false;
                if (s.queue.empty()) s.idle.notify_all();
                continue;
            }
            if (!next.done.empty()) recorder->give_back(std::move(next.done));
            for (auto &k : next.kept)
                if (let_go) let_go(std::move(k));
            next.kept.clear();
            const VkCommandBuffer cb = next.cb;
            const VkFence fence = next.fence;
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1;
            si.pCommandBuffers = &cb;
            VkResult r;
            {
                const std::lock_guard queue_held(queue_lock);
                r = vkQueueSubmit(queue, 1, &si, fence);
                // Failed: the fence signalled by an empty submission where it can be (retire waits on
                // it), the error reported at the next batch. (Not on a lost device: wait_fence.)
                if (r != VK_SUCCESS && !vk->lost(r, "vkQueueSubmit")) vkQueueSubmit(queue, 0, nullptr, fence);
            }
            submitted.fetch_add(1);
            if (fences->passed) fences->passed();
            held.lock();
            s.busy = false;
            if (r != VK_SUCCESS && s.error.empty())
                s.error = "xenos renderer: a batch's submission failed (VkResult " + std::to_string(static_cast<int>(r)) + ")";
            s.idle.notify_all(); // (await_submitted waits for this batch alone)
        }
    });
}

void xenos_renderer::submit_stop() {
    if (!submits) return;
    {
        const std::lock_guard held(submits->lock);
        submits->stop = true;
    }
    submits->wake.notify_all();
    submits->thread.join();
    if (recorder) command_recording::remove(recorder.get());
    recorder.reset();
    submits.reset();
}

bool xenos_renderer::fence_lost(VkFence fence) {
    if (vk->lost(vkGetFenceStatus(device, fence), "vkGetFenceStatus")) return true;
    const std::lock_guard queue_held(queue_lock);
    return vk->lost(vkQueueSubmit(vk->queue, 0, nullptr, VK_NULL_HANDLE), "vkQueueSubmit");
}

void xenos_renderer::end_oneshot(VkCommandBuffer cb) {
    const std::lock_guard queue_held(queue_lock);
    vk->end_oneshot(cb);
}

bool xenos_renderer::wait_fence(VkFence fence) {
    for (;;) {
        const VkResult r = vkWaitForFences(device, 1, &fence, VK_TRUE, 250'000'000);
        if (r == VK_SUCCESS) return true;
        if (vk->lost(r, "vkWaitForFences") || r != VK_TIMEOUT) return false;
        if (fence_lost(fence)) return false;
    }
}

void xenos_renderer::helpers_finish() {
    const auto from = std::chrono::steady_clock::now();
    helpers->finish();
    job_now.helpers_ns += ns_since(from);
}

void xenos_renderer::queue_idle() {
    const auto from = std::chrono::steady_clock::now();
    submit_drain();
    {
        const std::lock_guard queue_held(queue_lock);
        if (const VkResult r = vkQueueSubmit(vk->queue, 0, nullptr, idle_fence); r != VK_SUCCESS) {
            vk->lost(r, "vkQueueSubmit");
            return;
        }
    }
    if (wait_fence(idle_fence)) vkResetFences(device, 1, &idle_fence);
    job_now.parts_ns += ns_since(from);
}

void xenos_renderer::part_done(u32 which) {
    if (!std::exchange(part_fence_used[which], false)) return;
    const auto from = std::chrono::steady_clock::now();
    await_submitted(part_handed[which], UINT64_MAX);
    if (wait_fence(part_fences[which])) vkResetFences(device, 1, &part_fences[which]);
    job_now.parts_ns += ns_since(from);
}

void xenos_renderer::job_ended(u64 ns) {
    static const u64 limit = [] {
        const char *e = test_env("XBOX360_JOB_MS");
        return (e ? std::strtoull(e, nullptr, 0) : 100) * 1'000'000ull;
    }();
    if (!limit || ns < limit || job_lines >= 2000) return;
    ++job_lines;
    char stamp[16];
    wall_stamp(stamp);
    const job_account &j = job_now;
    const u64 known = j.fence_ns + j.parts_ns + j.results_ns + j.built_ns + j.waited_ns + j.moment_ns + j.state_ns + j.helpers_ns;
    const auto ms = [](u64 t) { return static_cast<double>(t) / 1e6; };
    std::fprintf(stderr,
                 "[xenos] %s a render job took %.0f ms: %.0f ms for the GPU to end %u earlier batches (interpreted draws in them at cost %llu, in %u "
                 "further parts), %.0f ms for its own earlier parts, %.0f ms taking results into RAM; %.0f ms building %u pipelines here, %.0f ms "
                 "waiting for %u, %.0f ms in %u moments for pipelines a compile thread had (%u ended without), %.0f ms for %u of the interpreter's "
                 "states; %.0f ms for the textures' helpers; the rest %.0f ms. %u commands, %u draws by the interpreter at cost %llu in %u further parts, %u "
                 "too costly for it, %u left out. Its phases: %.0f ms before recording, %.0f ms textures, %.0f ms looking ahead for pipelines, %.0f ms "
                 "for %u a thread had in some ms, %.0f ms passes and draws, %.0f ms making %u pipelines for copies between targets\n",
                 stamp, ms(ns), ms(j.fence_ns), j.fences, static_cast<unsigned long long>(j.fence_cost), j.fence_parts, ms(j.parts_ns), ms(j.results_ns),
                 ms(j.built_ns), j.built, ms(j.waited_ns), j.waited, ms(j.moment_ns), j.moments, j.moments_without, ms(j.state_ns), j.states,
                 ms(j.helpers_ns), ms(ns > known ? ns - known : 0), j.commands, j.interpreted, static_cast<unsigned long long>(j.cost), j.parts, j.costly,
                 j.left_out, ms(j.before_ns), ms(j.textures_ns), ms(j.ahead_ns), ms(j.settle_ns), j.settled, ms(j.draws_ns), ms(j.copies_ns), j.copies);
}

// Every batch handed over submitted: before anything else is submitted to the queue.
void xenos_renderer::submit_drain() {
    if (!submits) return;
    std::unique_lock held(submits->lock);
    submits->idle.wait(held, [this] { return submits->queue.empty() && !submits->busy; });
}

// What was handed over up to that number submitted, waited for up to that long; false: not yet. Before it is, a submission's fence
// is vkQueueSubmit's alone, on the submissions' thread (Vulkan has the fence given to a submission synchronised by the caller): neither asked nor waited on.
bool xenos_renderer::await_submitted(u64 number, u64 timeout_ns) {
    const auto there = [&] { return submitted.load() >= number; };
    if (!submits || there()) return true;
    if (!timeout_ns) return false;
    std::unique_lock held(submits->lock);
    if (timeout_ns != UINT64_MAX) return submits->idle.wait_for(held, std::chrono::nanoseconds(timeout_ns), there);
    submits->idle.wait(held, there);
    return true;
}

VkCommandBuffer xenos_renderer::begin_batch(in_flight &slot, u32 part) {
    const auto begin = [](VkCommandBuffer to) {
        vkResetCommandBuffer(to, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(to, &bi);
    };
    const VkCommandBuffer cb = part ? slot.more[part - 1] : slot.cb;
    if (!part) drop_batch(); // (one left by a failure)
    if (recorder) recorder->begin(cb), recorder->put(begin);
    else begin(cb);
    return cb;
}
xenos_renderer::side_thread::~side_thread() {
    {
        const std::lock_guard held(lock);
        stopping = true;
    }
    wake.notify_one();
    if (thread.joinable()) thread.join();
}
void xenos_renderer::side_thread::run(std::function<void()> &&what) {
    if (!thread.joinable())
        thread = std::thread([this] {
#if defined(__APPLE__)
            pthread_setname_np("xenos-beside");
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#elif !defined(_WIN32)
            pthread_setname_np(pthread_self(), "xenos-beside");
#endif
            std::unique_lock held(lock);
            for (;;) {
                wake.wait(held, [this] { return stopping || job; });
                if (!job) return;
                const std::function<void()> mine = std::exchange(job, nullptr);
                busy = true;
                held.unlock();
                mine();
                held.lock();
                busy = false;
                done.notify_one();
            }
        });
    {
        const std::lock_guard held(lock);
        job = std::move(what);
    }
    wake.notify_one();
}
// (Not begun yet: done here.)
void xenos_renderer::side_thread::wait() {
    std::unique_lock held(lock);
    if (const std::function<void()> mine = std::exchange(job, nullptr)) {
        held.unlock();
        mine();
        return;
    }
    done.wait(held, [this] { return !busy; });
}

void xenos_renderer::drop_batch() {
    if (!recorder || !recorder->recording()) return;
    auto chunks = recorder->end();
    submit_drain();
    recorder->give_back(std::move(chunks));
    kept_for_batch.clear();
}

bool xenos_renderer::submit(VkCommandBuffer cb, VkFence fence, std::string &error) {
    if (!submits) {
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        VkResult r;
        {
            const std::lock_guard queue_held(queue_lock);
            r = vkQueueSubmit(vk->queue, 1, &si, fence);
        }
        if (r == VK_SUCCESS) return true;
        error = vk->lost(r, "vkQueueSubmit") ? "xenos renderer: " + vk->lost_message() : "xenos renderer: a batch's submission failed";
        return false;
    }
    command_recorder::chunk_list chunks;
    if (recorder && recorder->records(cb)) chunks = recorder->end();
    {
        std::unique_lock held(submits->lock);
        if (!submits->error.empty()) {
            error = submits->error;
            submits->idle.wait(held, [this] { return submits->queue.empty() && !submits->busy; });
            kept_for_batch.clear();
            return false;
        }
        submits->queue.push_back({cb, fence, nullptr, std::move(chunks), std::exchange(kept_for_batch, {})});
    }
    ++handed;
    submits->wake.notify_one();
    return true;
}

namespace {
void print_phase_times();
}

void xenos_renderer::teardown() {
    if (general_asked || general_draws)
        std::fprintf(stderr, "[xenos] general variants of long pixel programs: %llu asked for, %llu draws with one (or with their own less early tests) while "
                             "their own was built, %llu waits for one, %.1f ms in all\n", static_cast<unsigned long long>(general_asked),
                     static_cast<unsigned long long>(general_draws), static_cast<unsigned long long>(general_waits), general_waits_ns / 1e6);
    if (stand_in_opening || stand_in_asked)
        std::fprintf(stderr, "[xenos renderer] general variants of the other programs, as halves (stands_in): %llu halves queued as the pack opened, %llu pairs asked for at their second "
                             "variant, %llu draws with one\n", static_cast<unsigned long long>(stand_in_opening), static_cast<unsigned long long>(stand_in_asked),
                     static_cast<unsigned long long>(stand_in_draws));
    if (open_draws)
        std::fprintf(stderr, "[xenos renderer] open variants, one a program with its state set at the draw: %llu halves queued as the pack opened, %llu draws with one, "
                             "%llu of them with their vertices interpreted, %llu without a pixel stage\n",
                     static_cast<unsigned long long>(stand_in_opening), static_cast<unsigned long long>(open_draws), static_cast<unsigned long long>(mixed_draws),
                     static_cast<unsigned long long>(stageless_draws));
    print_early();
    if (!device) return;
    submit_stop();
    complete(true);
    if (!vk->device_lost.load(std::memory_order_relaxed)) vkDeviceWaitIdle(device); // (lost: it need not return)
    print_phase_times(); // the last jobs' (a replay's few)
    if (kept_released)
        std::fprintf(stderr, "[xenos renderer] resolves kept on the GPU: %llu copies put into RAM when reached, %.1f MB\n",
                     static_cast<unsigned long long>(kept_released), kept_bytes_released / 1048576.0);
    if (zpd_marks_early)
        std::fprintf(stderr, "[xenos renderer] occlusion query blocks: %llu memory writes into them made before the GPU wrote them\n",
                     static_cast<unsigned long long>(zpd_marks_early));
    if (images_made)
        std::fprintf(stderr, "[xenos renderer] images: %llu made, %llu taken from the pool again\n", static_cast<unsigned long long>(images_made),
                     static_cast<unsigned long long>(images_reused));
    if (flat_draws || stencil_fills || depth_fills)
        std::fprintf(stderr, "[xenos renderer] clears not drawn, their tiles filled: %llu; targets cleared to such tiles: %llu whole, %llu in part; stencils cleared where they lie: %llu, depths: %llu; of all these %llu while an occlusion query counted, their samples added\n",
                     static_cast<unsigned long long>(flat_draws), static_cast<unsigned long long>(fill_clears_whole), static_cast<unsigned long long>(fill_clears),
                     static_cast<unsigned long long>(stencil_fills), static_cast<unsigned long long>(depth_fills), static_cast<unsigned long long>(fills_counted));
    for (u32 k = 0; k < 8; ++k)
        if (fills_checked[k] || fills_wrong[k])
            std::fprintf(stderr, "[xenos zpd] clears drawn to check their counts, %ux MSAA%s: %llu as known, %llu not\n", (k & 3) == 0 ? 1u : (k & 3) == 1 ? 2u : 4u,
                         k & 4 ? ", cut by the scissor" : "", static_cast<unsigned long long>(fills_checked[k]), static_cast<unsigned long long>(fills_wrong[k]));
    if (kept_made || kept_gathered)
        std::fprintf(stderr, "[xenos renderer] kept vertex buffers: %llu made, %zu held at the end; draws bound to one as it is %llu, "
                             "gathered into their own %llu; a kept buffer missing %llu times\n",
                     static_cast<unsigned long long>(kept_made), kept_buffers.size(), static_cast<unsigned long long>(kept_binds),
                     static_cast<unsigned long long>(kept_gathered), static_cast<unsigned long long>(kept_missing));
    if (slices_made)
        std::fprintf(stderr, "[xenos renderer] vertex arenas: %zu of %llu MB; kept vertex buffers made as slices of them %llu, %llu put into one more; "
                             "draws over several buffers bound to one arena %llu\n", vertex_arenas.size(),
                     static_cast<unsigned long long>(ARENA_BYTES >> 20), static_cast<unsigned long long>(slices_made), static_cast<unsigned long long>(kept_again),
                     static_cast<unsigned long long>(kept_spread));
    if (draw_sets_made)
        std::fprintf(stderr, "[xenos renderer] draws' sets (vertices, constants): %llu made, %llu draws bound one an earlier draw made\n",
                     static_cast<unsigned long long>(draw_sets_made), static_cast<unsigned long long>(draw_sets_reused));
    if (host_barriers_left)
        std::fprintf(stderr, "[xenos renderer] barriers to the host stage left out (this driver's work for one a walk of every resource, changing nothing): %llu\n",
                     static_cast<unsigned long long>(host_barriers_left));
    if (dest_left_in_place || dest_left_read)
        std::fprintf(stderr, "[xenos renderer] resolves whose destination's old bytes were left to the copy they carry on: %llu written in place, "
                             "%llu into a new copy (read from RAM)\n",
                     static_cast<unsigned long long>(dest_left_in_place), static_cast<unsigned long long>(dest_left_read));
    if (index_made)
        std::fprintf(stderr, "[xenos renderer] kept index buffers: %llu made, %zu held at the end; draws bound to one %llu; one missing %llu times\n",
                     static_cast<unsigned long long>(index_made), kept_index_buffers.size(), static_cast<unsigned long long>(index_binds),
                     static_cast<unsigned long long>(index_missing));
    close_pack();
    destroy_displays();
    // (A target grown while the next batch was planned is with the batch before it (recording_made), and where that one had retired
    // already it waits for the slot's next.)
    for (in_flight &slot : slots) free_made(slot.made);
    for (auto &[key, f] : framebuffers) vkDestroyFramebuffer(device, f, nullptr);
    framebuffers.clear();
    for (auto &[key, t] : targets) free_image(t.img);
    targets.clear();
    for (auto &[image, view] : stencil_views) vkDestroyImageView(device, view, nullptr);
    stencil_views.clear();
    for (auto &[key, t] : texture_cache) free_image(t.img);
    texture_cache.clear();
    if (decode_cache_made)
        std::fprintf(stderr, "[xenos renderer] decodes from resolves' GPU copies kept across batches: %llu made, %llu used again, %llu brought up to date in part\n",
                     static_cast<unsigned long long>(decode_cache_made), static_cast<unsigned long long>(decode_cache_hits), static_cast<unsigned long long>(decode_cache_parts));
    for (auto &[key, d] : decode_cache) {
        if (d.words) destroy_view(d.words);
        free_image(d.img);
    }
    decode_cache.clear();
    decode_cache_bytes = 0;
    kept_buffers.each([&](kept_buffer &k) {
        if (k.arena < 0) free_buffer(k.b);
    });
    kept_buffers.clear();
    for (auto &a : vertex_arenas) {
        vmaClearVirtualBlock(a.block);
        vmaDestroyVirtualBlock(a.block);
        free_buffer(a.b);
    }
    vertex_arenas.clear();
    kept_index_buffers.each([&](kept_buffer &k) { free_buffer(k.b); });
    kept_index_buffers.clear();
    if (links_cropped || links_reversed)
        std::fprintf(stderr, "[xenos renderer] linked textures cut from their pictures %llu, their components reversed %llu\n",
                     static_cast<unsigned long long>(links_cropped), static_cast<unsigned long long>(links_reversed));
    for (auto &[key, p] : pictures) {
        if (p.swapped) destroy_view(p.swapped);
        for (VkImageView v : p.reversed)
            if (v) destroy_view(v);
        free_image(p.img);
    }
    pictures.clear();
    for (auto &p : parked_pictures) {
        if (p.swapped) destroy_view(p.swapped);
        for (VkImageView v : p.reversed)
            if (v) destroy_view(v);
        free_image(p.img);
    }
    parked_pictures.clear();
    texture_cache_bytes = 0;
    edram_owner.fill(0);
    edram_owed.fill(0);
    edram_owed_tiles = 0;
    owed_rects.clear();
    view_dests.clear();
    ++edram_generation;
    for (auto &[key, p] : pipelines) vkDestroyPipeline(device, p, nullptr);
    for (auto &[key, one] : linked)
        if (!one.open) vkDestroyPipeline(device, one.p, nullptr);
    for (auto &[key, p] : small_parts) vkDestroyPipeline(device, p, nullptr);
    for (const VkPipeline half : own_halves) vkDestroyPipeline(device, half, nullptr);
    own_halves.clear();
    linked.clear(), stand_ins.clear();
    small_parts.clear();
    pipelines.clear();
    for (auto &[key, m] : modules) vkDestroyShaderModule(device, m, nullptr);
    modules.clear();
    for (auto &[key, s] : samplers) vkDestroySampler(device, s, nullptr);
    samplers.clear(), samplers_recent.fill({});
    free_buffer(quads_in_order), quads_in_order = {}, quads_in_order_count = 0;
    free_image(dummy_texture);
    free_buffer(dummy_vertices);
    if (take_counts[0] + take_counts[1] + take_counts[2] + take_counts[3])
        std::fprintf(stderr, "[xenos renderer] pages taken back alone %llu; not: newest resolve not recorded yet %llu, its encode put off %llu, in flight %llu\n",
                     static_cast<unsigned long long>(take_counts[0]), static_cast<unsigned long long>(take_counts[1]),
                     static_cast<unsigned long long>(take_counts[2]), static_cast<unsigned long long>(take_counts[3]));
    if (tiles_written_over)
        std::fprintf(stderr, "[xenos renderer] EDRAM tiles not carried over to a target whose draw or clear writes them whole: %llu\n", static_cast<unsigned long long>(tiles_written_over));
    if (strips_joined || strips_alone || strips_unplaced)
        std::fprintf(stderr, "[xenos renderer] strips' resolves into their surface's picture alone: %llu; into one of their own and copied on: %llu; with no picture there: %llu\n",
                     static_cast<unsigned long long>(strips_alone), static_cast<unsigned long long>(strips_joined), static_cast<unsigned long long>(strips_unplaced));
    if (textures_by_resolve || textures_by_resolve_left || textures_twice)
        std::fprintf(stderr, "[xenos renderer] textures written by the resolve of their bytes: %llu (the bytes of %llu put off, read back from the texture where asked for); "
                             "decoded after it all the same %llu; resolves with more than one texture there %llu\n",
                     static_cast<unsigned long long>(textures_by_resolve), static_cast<unsigned long long>(textures_by_resolve_put_off),
                     static_cast<unsigned long long>(textures_by_resolve_left), static_cast<unsigned long long>(textures_twice));
    if (checked_texels)
        std::fprintf(stderr, "[xenos renderer] textures written by a resolve held against the usual way: %llu texels, %llu differ; their bytes made back: %llu words, %llu differ\n",
                     static_cast<unsigned long long>(checked_texels), static_cast<unsigned long long>(checked_texels_wrong), static_cast<unsigned long long>(checked_words),
                     static_cast<unsigned long long>(checked_words_wrong));
    if (resolves_dead)
        std::fprintf(stderr, "[xenos renderer] resolves not converted, the next one writing all their bytes: %llu\n", static_cast<unsigned long long>(resolves_dead));
    if (view_pictures_made || view_pictures_same)
        std::fprintf(stderr, "[xenos renderer] views' pictures made from their owners: %llu (%llu more held the pixels already)\n",
                     static_cast<unsigned long long>(view_pictures_made), static_cast<unsigned long long>(view_pictures_same));
    if (encodes_deferred || encodes_pictured_now)
        std::fprintf(stderr, "[xenos renderer] kept resolves' encodes put off %llu (%llu of them reading the destination's picture): run when read %llu, "
                             "dropped unread %llu, cut by pages %llu; %llu more made at once from the picture\n",
                     static_cast<unsigned long long>(encodes_deferred), static_cast<unsigned long long>(encodes_pictured),
                     static_cast<unsigned long long>(encodes_flushed), static_cast<unsigned long long>(encodes_dropped), static_cast<unsigned long long>(encodes_cut),
                     static_cast<unsigned long long>(encodes_pictured_now));
    if (owed_marked)
        std::fprintf(stderr, "[xenos renderer] views' trips owed (their owners' images hold more than EDRAM's words): %llu resolves left one; made %llu (%llu carried into "
                             "the surface then, the rest held there); tiles written whole first %llu; resolves not taken as views for a tile owed %llu, that read them through the words %llu\n",
                     static_cast<unsigned long long>(owed_marked), static_cast<unsigned long long>(owed_settled), static_cast<unsigned long long>(owed_carried),
                     static_cast<unsigned long long>(owed_written_over), static_cast<unsigned long long>(owed_not_viewed), static_cast<unsigned long long>(views_rounded));
    if (views_through + views_pictured + views_copied + views_mirrored)
        std::fprintf(stderr, "[xenos renderer] resolves read through another target's view: %llu straight from the owner, %llu by a picture written from it, %llu copied into "
                             "the surface (the tiles left the owner's), %llu held by the surface already\n",
                     static_cast<unsigned long long>(views_through), static_cast<unsigned long long>(views_pictured), static_cast<unsigned long long>(views_copied),
                     static_cast<unsigned long long>(views_mirrored));
    if (links_bound)
        std::fprintf(stderr, "[xenos renderer] draws' textures bound to resolves' pictures: %llu (%llu to a 32-bit float one, %llu to a depth resolve's, "
                             "%llu read at 16 bits a component); depth resolves whose conversion wrote their picture too: %llu\n",
                     static_cast<unsigned long long>(links_bound), static_cast<unsigned long long>(links_bound_float),
                     static_cast<unsigned long long>(links_bound_depth), static_cast<unsigned long long>(links_bound_as16),
                     static_cast<unsigned long long>(depth_pictures_written));
    for (auto &[base, m] : memories) {
        for (auto &e : m.pending) free_buffer(e.pixels), free_buffer(e.stencil);
        free_buffer(m.bytes);
    }
    memories.clear();
    {
        const std::lock_guard held(kept_lock);
        kept_copies.clear();
        finished_submission = 0;
    }
    drain_pools();
    releaser.reset();
    if (sampled_memory) vmaDestroyPool(vk->allocator, std::exchange(sampled_memory, VK_NULL_HANDLE)); // (its images are all gone)
    if (idle_fence) vkDestroyFence(device, idle_fence, nullptr), idle_fence = VK_NULL_HANDLE;
    for (VkFence &f : part_fences)
        if (f) vkDestroyFence(device, f, nullptr), f = VK_NULL_HANDLE;
    part_fence_used = {};
    for (auto &slot : slots) {
        if (slot.fence) fences->let_go(slot.fence), vkDestroyFence(device, slot.fence, nullptr);
        if (slot.cb) vkFreeCommandBuffers(device, batch_pool, 1, &slot.cb);
        if (slot.more[0]) vkFreeCommandBuffers(device, batch_pool, in_flight::MORE, slot.more.data());
        if (slot.pool) vkDestroyDescriptorPool(device, slot.pool, nullptr);
        if (slot.queries) vkDestroyQueryPool(device, slot.queries, nullptr);
        if (slot.samples) vkDestroyQueryPool(device, slot.samples, nullptr);
        slot = {};
    }
    if (batch_pool) vkDestroyCommandPool(device, batch_pool, nullptr);
    batch_pool = VK_NULL_HANDLE;
    next_slot = 0;
    submissions = completed = 0;
    for (auto &[key, p] : passes)
        if (p) vkDestroyRenderPass(device, p, nullptr);
    passes.clear();
    for (auto &[key, p] : colour_passes)
        if (p) vkDestroyRenderPass(device, p, nullptr);
    colour_passes.clear();
    for (auto &[key, p] : clearing_passes) vkDestroyRenderPass(device, p, nullptr);
    clearing_passes.clear();
    for (auto &[key, p] : copy_pipelines)
        if (p) vkDestroyPipeline(device, p, nullptr);
    copy_pipelines.clear();
    for (VkShaderModule &m : copy_modules)
        if (m) vkDestroyShaderModule(device, std::exchange(m, VK_NULL_HANDLE), nullptr);
    if (copy_layout) vkDestroyPipelineLayout(device, std::exchange(copy_layout, VK_NULL_HANDLE), nullptr);
    if (copy_set_layout) vkDestroyDescriptorSetLayout(device, std::exchange(copy_set_layout, VK_NULL_HANDLE), nullptr);
    blend_support.clear();
    interp_teardown();
    if (layout) vkDestroyPipelineLayout(device, layout, nullptr);
    if (set_layout) vkDestroyDescriptorSetLayout(device, set_layout, nullptr);
    if (texture_set_layout) vkDestroyDescriptorSetLayout(device, texture_set_layout, nullptr);
    layout = {};
    set_layout = texture_set_layout = {};
    release_ram_import();
    if (zpd_running.handle) {
        vmaInvalidateAllocation(vk->allocator, zpd_running.allocation, 0, VK_WHOLE_SIZE);
        std::array<u32, 4 + ZPD_CASES * ZPD_CASE_WORDS> r;
        std::memcpy(r.data(), zpd_running.mapped, sizeof r);
        for (u32 n = 0; n < std::min(r[2], ZPD_CASES); ++n) {
            const u32 *c = &r[4 + n * ZPD_CASE_WORDS];
            say_left_out(c[0], c + 1, c + 9, false);
        }
        zpd_left_out += r[2], zpd_left_zero += r[3];
        free_buffer(zpd_running);
    }
    if (zpd_early_again)
        std::fprintf(stderr, "[xenos renderer] occlusion queries ended in a block whose last result was still to come: %llu, the block changed by the game before "
                             "theirs in %llu\n",
                     static_cast<unsigned long long>(zpd_early_again), static_cast<unsigned long long>(zpd_early_changed));
    zpd_early_again = zpd_early_changed = 0;
    zpd_reuse.reset();
    if (rounded_draws)
        std::fprintf(stderr, "[xenos renderer] draws whose depth was rounded as EDRAM's words are: %llu\n", static_cast<unsigned long long>(rounded_draws));
    rounded_draws = 0;
    if (zpd_left_out)
        std::fprintf(stderr, "[xenos renderer] occlusion results not written, their blocks changed since the event: %llu, %llu of them all zero\n",
                     static_cast<unsigned long long>(zpd_left_out), static_cast<unsigned long long>(zpd_left_zero));
    if (zpd_overtaken)
        std::fprintf(stderr, "[xenos renderer] occlusion results the game wrote over as they were put there, its words left: %llu\n",
                     static_cast<unsigned long long>(zpd_overtaken));
    zpd_overtaken = 0;
    zpd_left_out = zpd_left_zero = 0;
    drain_pools(); // (those two: the pools were emptied before them)
    if (zpd_pipeline) vkDestroyPipeline(device, zpd_pipeline, nullptr), zpd_pipeline = {};
    if (lay_pipeline) vkDestroyPipeline(device, lay_pipeline, nullptr), lay_pipeline = {};
    if (lay_layout) vkDestroyPipelineLayout(device, lay_layout, nullptr), lay_layout = {};
    if (lay_set_layout) vkDestroyDescriptorSetLayout(device, lay_set_layout, nullptr), lay_set_layout = {};
    if (zpd_layout) vkDestroyPipelineLayout(device, zpd_layout, nullptr), zpd_layout = {};
    if (zpd_set_layout) vkDestroyDescriptorSetLayout(device, zpd_set_layout, nullptr), zpd_set_layout = {};
    for (auto &[hash, p] : export_pipelines)
        if (p) vkDestroyPipeline(device, p, nullptr);
    export_pipelines.clear();
    for (auto &o : export_outputs) free_buffer(o.data);
    export_outputs.clear();
    if (kept_dropped) std::fprintf(stderr, "[xenos renderer] kept copies let go unread, nothing waited for: %llu\n", static_cast<unsigned long long>(kept_dropped));
    if (export_copies || export_constants)
        std::fprintf(stderr, "[xenos renderer] memory exports' results read on the GPU before they were in RAM: %llu as vertices, %llu as a draw's constants%s\n", static_cast<unsigned long long>(export_copies),
                     static_cast<unsigned long long>(export_constants),
                     export_copies_lacking ? " (some not held: RAM's older bytes read)" : "");
    if (export_checks[0])
        std::fprintf(stderr, "[xenos renderer] XBOX360_EXPORT_VERIFY: %llu memory exports compared with the CPU's, %llu differed (%llu bytes)\n",
                     static_cast<unsigned long long>(export_checks[0]), static_cast<unsigned long long>(export_checks[1]),
                     static_cast<unsigned long long>(export_checks[2]));
    for (VkPipeline &p : view_picture_pipelines)
        if (p) vkDestroyPipeline(device, p, nullptr), p = {};
    for (VkPipeline &p : resolve_direct_pipelines)
        if (p) vkDestroyPipeline(device, p, nullptr), p = VK_NULL_HANDLE;
    for (VkPipeline *p : {&resolve_picture_pipelines[0], &resolve_picture_pipelines[1], &resolve_buffers_picture_pipeline})
        if (*p) vkDestroyPipeline(device, *p, nullptr), *p = {};
    for (const std::span<VkPipeline> list : {std::span<VkPipeline>(resolve_texture_pipelines), std::span<VkPipeline>(depth_texture_pipelines)})
        for (VkPipeline &p : list)
            if (p) vkDestroyPipeline(device, p, nullptr), p = VK_NULL_HANDLE;
    if (words_pipeline) vkDestroyPipeline(device, words_pipeline, nullptr), words_pipeline = VK_NULL_HANDLE;
    for (VkPipelineLayout *l : {&resolve_texture_layout, &depth_texture_layout})
        if (*l) vkDestroyPipelineLayout(device, *l, nullptr), *l = VK_NULL_HANDLE;
    for (VkDescriptorSetLayout *l : {&resolve_texture_set_layout, &depth_texture_set_layout})
        if (*l) vkDestroyDescriptorSetLayout(device, *l, nullptr), *l = VK_NULL_HANDLE;
    for (VkPipelineLayout *l : {&resolve_picture_layout, &resolve_buffers_picture_layout})
        if (*l) vkDestroyPipelineLayout(device, *l, nullptr), *l = {};
    for (VkDescriptorSetLayout *l : {&resolve_picture_set_layout, &resolve_buffers_picture_set_layout})
        if (*l) vkDestroyDescriptorSetLayout(device, *l, nullptr), *l = {};
    for (VkPipeline *p : {&resolve_pipeline, &untile_direct_pipeline, &untile_pipeline, &depth_sample_pipeline, &colour_sample_pipeline})
        if (*p) vkDestroyPipeline(device, *p, nullptr), *p = {};
    for (VkPipelineLayout *l : {&view_picture_layout, &resolve_direct_layout, &untile_direct_layout, &resolve_layout, &untile_layout, &depth_sample_layout, &colour_sample_layout, &export_layout})
        if (*l) vkDestroyPipelineLayout(device, *l, nullptr), *l = {};
    for (VkDescriptorSetLayout *l : {&view_picture_set_layout, &resolve_direct_set_layout, &untile_direct_set_layout, &resolve_set_layout, &untile_set_layout, &depth_sample_set_layout, &colour_sample_set_layout, &export_set_layout, &export_texture_set_layout})
        if (*l) vkDestroyDescriptorSetLayout(device, *l, nullptr), *l = {};
    device = {};
}

u64 xenos_renderer::export_key(u64 hash) { return mix(mix(0xcbf29ce484222325ull ^ EXPORT, hash), hash >> 32); }

VkPipeline xenos_renderer::export_pipeline(const X::shader &vs, std::string &error) {
    if (const auto found = export_pipelines.find(vs.hash); found != export_pipelines.end()) return found->second;
    // Nothing stands in for a memory export, so the batch waits for it. Built here, with no cache but the driver's own, two such
    // batches of Rise of the Tomb Raider's first start had stood 0.8 and 0.3 s on a Steam Deck.
    bool not_ready = false;
    VkPipeline pipeline = pack_take(export_key(vs.hash), false, not_ready);
    if (!pipeline) {
        const auto start = std::chrono::steady_clock::now();
        pipeline = make_export(vs, pipeline_cache, error);
        ++job_now.built, job_now.built_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    }
    if (!pipeline) return VK_NULL_HANDLE;
    pack_note_export(vs);
    return export_pipelines[vs.hash] = pipeline;
}

VkPipeline xenos_renderer::make_export(const X::shader &vs, VkPipelineCache cache, std::string &error) const {
    const std::vector<u32> code = export_generator->module(vs.program, 0);
    if (code.empty()) {
        error = "xenos renderer: a memory export's vertex shader the GPU's path cannot translate";
        return VK_NULL_HANDLE;
    }
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = code.size() * 4;
    mi.pCode = code.data();
    VkShaderModule module{};
    if (vkCreateShaderModule(device, &mi, nullptr, &module) != VK_SUCCESS) {
        error = "xenos renderer: a memory export's shader module could not be made";
        return VK_NULL_HANDLE;
    }
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
    ci.layout = export_layout;
    VkPipeline pipeline{};
    const bool ok = vkCreateComputePipelines(device, cache, 1, &ci, nullptr, &pipeline) == VK_SUCCESS && pipeline;
    vkDestroyShaderModule(device, module, nullptr);
    if (!ok) error = "xenos renderer: a memory export's compute pipeline could not be made";
    return ok ? pipeline : VK_NULL_HANDLE;
}

VkRenderPass xenos_renderer::pass_for(const formats &color, u32 msaa) {
    if (const auto found = passes.find({color, msaa}); found != passes.end()) return found->second;
    std::array<VkAttachmentDescription, 5> attachments{};
    std::array<VkAttachmentReference, 4> color_refs{};
    u32 count = 0, refs = 0;
    for (u32 i = 0; i < 4; ++i) {
        color_refs[i] = {VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED};
        if (color[i] == VK_FORMAT_UNDEFINED) continue;
        VkAttachmentDescription &a = attachments[count];
        a.format = color[i];
        a.initialLayout = a.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color_refs[i] = {count++, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        refs = i + 1;
    }
    attachments[count].format = depth_format;
    attachments[count].initialLayout = attachments[count].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    const VkAttachmentReference depth_ref{count++, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    for (u32 i = 0; i < count; ++i) {
        VkAttachmentDescription &a = attachments[i];
        a.samples = samples_of(msaa);
        a.loadOp = a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        a.storeOp = a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = refs;
    subpass.pColorAttachments = color_refs.data();
    subpass.pDepthStencilAttachment = &depth_ref;
    constexpr VkPipelineStageFlags attachment_stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                                       VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                                       VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    constexpr VkAccessFlags attachment_access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    VkSubpassDependency dependencies[2]{};
    dependencies[0] = {VK_SUBPASS_EXTERNAL, 0, attachment_stages | VK_PIPELINE_STAGE_TRANSFER_BIT, attachment_stages,
                       attachment_access | VK_ACCESS_TRANSFER_WRITE_BIT, attachment_access, 0};
    dependencies[1] = {0, VK_SUBPASS_EXTERNAL, attachment_stages, attachment_stages | VK_PIPELINE_STAGE_TRANSFER_BIT,
                       attachment_access, attachment_access | VK_ACCESS_TRANSFER_READ_BIT, 0};
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = count;
    rpi.pAttachments = attachments.data();
    rpi.subpassCount = 1;
    rpi.pSubpasses = &subpass;
    rpi.dependencyCount = 2;
    rpi.pDependencies = dependencies;
    VkRenderPass pass{};
    if (vkCreateRenderPass(device, &rpi, nullptr, &pass) != VK_SUCCESS) return VK_NULL_HANDLE;
    return passes[{color, msaa}] = pass;
}

bool xenos_renderer::blendable(VkFormat color) {
    if (const auto found = blend_support.find(color); found != blend_support.end()) return found->second;
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(vk->phys, color, &fp);
    return blend_support[color] = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) != 0;
}

// A colour target's tiles into another's where EDRAM's same bits mean other values: 2:10:10:10
// unsigned normalised (format 2, the host's 10:10:10:2) and 7e3 (3, 0xC, half floats here). The code
// the copy's draw takes (xenos_edram_copy.frag): the source's encoding in bits 0-3, the
// destination's in 4-7 (1 unsigned normalised, 2 7e3); 0 where none is needed. An 8:8:8:8 gamma target
// (format 1) holds EDRAM's own bytes (encoded as the pixel shader writes them, xenos_linear_to_gamma):
// 8:8:8:8's kind of word. Rise of the Tomb Raider clears its 8:8:8:8 gamma light buffer by writing depth
// over its EDRAM (at 640x360, 4x MSAA); not carried over, each frame's lights went onto the last's and
// the room behind its menus burned out within seconds.
u32 xenos_renderer::word_kind(const target &t) {
    if (t.depth) return 0;
    const u32 k = t.format == 2 ? 1 : t.format == 3 || t.format == 0xc ? 2 : t.format == 0 ? 3 : t.format == 1 ? (gamma_as_linear ? 6 : 3)
                : t.format == 6 ? 4 : t.format == 0xe ? 5 : 0;
    return k && t.img.format == color_format(t.format) ? k : 0;
}

u32 xenos_renderer::colour_recode(const target &from, const target &to) {
    const u32 a = word_kind(from), b = word_kind(to);
    if (!a || !b || a == b || (from.samples != to.samples && !vk->sample_rate_shading)) return 0;
    return a | b << 4;
}

VkFormat xenos_renderer::color_format(u32 format) {
    // Xenia's ColorRenderTargetFormat numbering: 0 k_8_8_8_8, 0xE k_32_FLOAT; 2 k_2_10_10_10 (unsigned
    // normalised) as the host's 10:10:10:2; 3 k_2_10_10_10_FLOAT and 0xC (as 16:16:16:16) (7e3, which no
    // host has), 6 k_16_16_FLOAT and 7 k_16_16_16_16_FLOAT as half floats; 4 k_16_16 and 5
    // k_16_16_16_16 (fixed point, -32 to 32 in 16 bits) as 32-bit floats where the device can
    // (fixed_as_float32), else half floats. Each four components but 0xE's one and 0xF's
    // (k_32_32_FLOAT) two.
    return format == 0xe                             ? VK_FORMAT_R32_SFLOAT
           : format == 0xf                           ? VK_FORMAT_R32G32_SFLOAT
           : format == 2                             ? PACKED10_FORMAT
           : format == 1 && gamma_as_linear          ? VK_FORMAT_R16G16B16A16_UNORM
           : (format == 4 || format == 5) && fixed_as_float32 ? VK_FORMAT_R32G32B32A32_SFLOAT
           : format == 3 || format == 4 || format == 5 || format == 6 || format == 7 || format == 0xc ? VK_FORMAT_R16G16B16A16_SFLOAT
                                                       : TARGET_FORMAT;
}

// XBOX360_EXTENT_USE=mask (a bisecting aid): where a draw's screen extent bounds it: 1 its target's
// rows, 2 its EDRAM sync, 4 its pass's area, 8 its scissor. All by default.
static u32 extent_use() {
    static const u32 m = test_env("XBOX360_EXTENT_USE") ? static_cast<u32>(std::strtoul(test_env("XBOX360_EXTENT_USE"), nullptr, 0)) : 15u;
    return m;
}

xenos_renderer::target *xenos_renderer::target_for(bool depth, u32 base, u32 pitch, u32 msaa, u32 format, u32 rows, std::string &error) {
    rows = std::clamp((rows + 15) & ~15u, 16u, 16384u);
    // XBOX360_DEBUG_MIN_TARGET_ROWS=n (a test of live's history in a replay): every target at least n rows tall, as
    // a live run's are where an earlier, taller frame made them (Far Cry 3's 720-row menus before its 704-row scenes).
    static const u32 min_rows = test_env("XBOX360_DEBUG_MIN_TARGET_ROWS") ? static_cast<u32>(std::atoi(test_env("XBOX360_DEBUG_MIN_TARGET_ROWS"))) : 0;
    rows = std::max(rows, std::min((min_rows + 15) & ~15u, 16384u));
    if (depth) format = 0;
    // 2:10:10:10 float by its two names (3, and 0xC "as 16:16:16:16", which only blends at another precision): the same bits
    // in EDRAM, so one image. Apart, a game that draws its scene as one and its blended draws as the other had the whole
    // target copied at each change (Red Dead Redemption: ~25 times in three pictures). XBOX360_ONE_FLOAT10=0: apart.
    static const bool one_float10 = !(test_env("XBOX360_ONE_FLOAT10") && test_env("XBOX360_ONE_FLOAT10")[0] == '0');
    if (format == 0xc && one_float10) format = 3;
    const u64 key = target_key(depth, base, pitch, msaa, format);
    auto found = targets.find(key);
    if (found != targets.end() && found->second.height >= rows) return &found->second;
    // Making or growing one frees what batches in flight may still read: they retire first.
    complete(true);
    ++targets_made;
    target made;
    made.width = pitch;
    made.height = rows;
    made.samples = samples_of(msaa);
    made.depth = depth;
    made.format = format;
    made.key = key;
    made.base = base;
    made.pitch = pitch;
    made.msaa = msaa;
    const VkImageUsageFlags usage = (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) |
                                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!make_image(pitch, rows, depth ? depth_format : color_format(format), made.samples, usage, made.img)) {
        error = "xenos renderer: a render target's image could not be made";
        return nullptr;
    }
    const VkImageAspectFlags aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    const VkImageLayout kept = depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkAccessFlags kept_access = depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                                            : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    const VkPipelineStageFlags kept_stage = depth ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                                                  : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    // After the batches before it (the rows a grown target keeps are theirs).
    submit_drain();
    VkCommandBuffer cb = vk->begin_oneshot();
    target_barrier(cb, made, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    const VkImageSubresourceRange all{aspect, 0, 1, 0, 1};
    if (depth) {
        const VkClearDepthStencilValue zero{};
        vkCmdClearDepthStencilImage(cb, made.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &all);
    } else {
        const VkClearColorValue zero{};
        vkCmdClearColorImage(cb, made.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &all);
    }
    if (found != targets.end()) {
        // Grown: the rows it had, kept.
        target &old = found->second;
        target_barrier(cb, old, kept, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, kept_access, VK_ACCESS_TRANSFER_READ_BIT, kept_stage,
                VK_PIPELINE_STAGE_TRANSFER_BIT);
        // After the clear above: both write the image (the synchronization layer's find).
        target_barrier(cb, made, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkImageCopy region{};
        region.srcSubresource = region.dstSubresource = {aspect, 0, 0, 1};
        region.extent = {old.width, old.height, 1};
        vkCmdCopyImage(cb, old.img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, made.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &region);
    } else {
        report_unmodelled("xenos renderer", depth ? "EDRAM's depth and stencil before anything is drawn into them: zeros (no source gives its power-on contents)"
                                                  : "EDRAM before anything is drawn into it: zeros (no source gives its power-on contents)");
    }
    target_barrier(cb, made, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kept, VK_ACCESS_TRANSFER_WRITE_BIT, kept_access,
            VK_PIPELINE_STAGE_TRANSFER_BIT, kept_stage);
    end_oneshot(cb);
    if (found != targets.end()) {
        // Its framebuffers, stencil view and image: freed now, or, where a batch is being recorded
        // (a target grown in the middle of one), with that batch, which may already use them (a
        // driver that encodes at submission, as MoltenVK does, would read them freed: Halo 3's
        // crash in MVKCommandEncoder::endRenderpass).
        const VkImage gone = found->second.img.handle;
        for (auto it = framebuffers.begin(); it != framebuffers.end();) {
            if (std::find(it->first.begin(), it->first.end(), gone) != it->first.end()) {
                if (recording_made) recording_made->framebuffers.push_back(it->second);
                else vkDestroyFramebuffer(device, it->second, nullptr);
                it = framebuffers.erase(it);
            } else {
                ++it;
            }
        }
        if (const auto view = stencil_views.find(gone); view != stencil_views.end()) {
            if (recording_made) recording_made->views.push_back(view->second);
            else vkDestroyImageView(device, view->second, nullptr);
            stencil_views.erase(view);
        }
        if (recording_made) recording_made->images.push_back(found->second.img);
        else free_image(found->second.img);
        targets.erase(found);
    }
    return &(targets[key] = made);
}

namespace {
// The batch being recorded's makeup (in_flight::makeup): 0 draws, 1 resolves, 2 render passes
// begun, 3 EDRAM copy regions, 4 EDRAM copy commands, 5 texture decodes, 6 resolve encodes, 7 texture
// uploads.
std::array<u32, 8> recording_makeup{};
struct clock_point_holder {
    std::chrono::steady_clock::time_point at{};
    bool set{};
};
// XBOX360_RENDER_TIMES set: each job's phases timed, summed and printed every 500 jobs.
struct job_times {
    bool on = test_env("XBOX360_RENDER_TIMES") != nullptr;
    bool empty = on && test_env("XBOX360_RENDER_TIMES")[0] == '2';
    bool each = on && test_env("XBOX360_RENDER_TIMES")[0] == '3';
    // =4: a timestamp at each end of a batch only (one after every command splits each render pass
    // on a tiling GPU, Apple's, and the time measured is mostly that): the GPU's busy time.
    // =5: as 4, and a timestamp wherever the work changes kind with no pass open: the GPU's time by
    // kind (passes by their targets, EDRAM copies, readbacks, encodes, decodes).
    bool phases = on && test_env("XBOX360_RENDER_TIMES")[0] == '5';
    bool whole = on && (test_env("XBOX360_RENDER_TIMES")[0] == '4' || phases);
    // A replay repeating its dump (XBOX360_REPLAY_REPEAT): reported once a pass, not every 500 jobs.
    bool quiet{};
    std::array<double, 8> phase_ms{};
    std::array<u64, 8> phase_n{};
    // Why draw passes ended: a resolve, a texture's decode, an EDRAM sync, other targets, the batch's end.
    std::array<u64, 6> pass_ends{};
    // Decodes of textures read from a resolve's GPU copy (=5): how many, and how many repeat a key (the
    // copy, its write, the address, the layout) an earlier batch decoded: work a cache across batches
    // would save. The keys of the last 65,536 decodes.
    u64 decodes_n{}, decodes_repeat{};
    // The renderer's encode census (XBOX360_ENCODE_CENSUS) since the last print, handed in before each.
    std::array<u64, 6> census_counts{};
    bool census_on{};
    // And by texture format, size and whether tiled (the format's number, width, height, tiled): count.
    std::map<std::tuple<u32, u32, u32, u32>, u64> decode_shapes;
    std::unordered_set<u64> decode_keys;
    std::deque<u64> decode_order;
    void note_decode(u64 key) {
        ++decodes_n;
        if (decode_keys.count(key)) {
            ++decodes_repeat;
            return;
        }
        decode_keys.insert(key);
        decode_order.push_back(key);
        if (decode_order.size() > 65536) decode_keys.erase(decode_order.front()), decode_order.pop_front();
    }
    // Passes by target (width, height, samples, formats) and draws a pass: time and count.
    std::map<std::tuple<u32, u32, u32, u32, u32>, std::pair<double, u64>> pass_ms;
    // =3: draws' GPU time by their shaders (pixel, vertex), since the last print.
    struct shader_time { double ms{}, longest{}; u64 n{}; u32 ps_words{}; };
    std::map<std::pair<u64, u64>, shader_time> by_shader;
    double batches_gpu{}, batches_gpu_printed{};
    clock_point_holder last_print{};
    double targets{}, record{}, gpu{}, readback{}, empty_ms{}, waited{};
    // Of record: binding the draws' textures (decodes, uploads, sets) and the loop recording the passes and draws.
    double rec_textures{}, rec_draws{};
    // GPU timestamps (each slot's query pool): 0 at the start, 1 after the texture uploads, 2 + n
    // after command n.
    double period{};
    double uploads_gpu{}, draws_gpu{}, resolves_gpu{}, clears_gpu{};
    u64 draws{}, edram_copies{};
    u64 jobs{}, commands{}, resolves{};
    using clock = std::chrono::steady_clock;
    static double ms(clock::time_point a, clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); }
    // (In one write: on the render thread, some hundred lines each written by itself took it 60 to 130 ms on Windows, every 500 jobs.)
    std::string report;
    void say(const char *format, ...) __attribute__((format(printf, 2, 3))) {
        char line[1024];
        va_list args;
        va_start(args, format);
        const int n = std::vsnprintf(line, sizeof line, format, args);
        va_end(args);
        if (n > 0) report.append(line, std::min<size_t>(static_cast<size_t>(n), sizeof line - 1));
    }
    void print() {
        report.clear();
        if (each && !by_shader.empty()) {
            std::vector<std::pair<std::pair<u64, u64>, shader_time>> v(by_shader.begin(), by_shader.end());
            std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second.ms > b.second.ms; });
            double all = 0, interpreted = 0;
            for (const auto &e : v) all += e.second.ms, interpreted += e.second.ps_words >> 31 ? e.second.ms : 0;
            say("[xenos draw times] draws' GPU time %.0f ms since the last, %.0f ms of it interpreted, by shaders (pixel, vertex):\n", all, interpreted);
            for (size_t i = 0; i < v.size() && i < 12; ++i)
                say("[xenos draw times]   %s ps %016llx (%u words) vs %016llx: %.1f ms in %llu draws (%.3f ms each, the longest %.3f)\n",
                             v[i].second.ps_words >> 31 ? "interpreted" : "own", static_cast<unsigned long long>(v[i].first.first), v[i].second.ps_words & ~(1u << 31),
                             static_cast<unsigned long long>(v[i].first.second), v[i].second.ms,
                             static_cast<unsigned long long>(v[i].second.n), v[i].second.ms / std::max<u64>(1, v[i].second.n), v[i].second.longest);
            by_shader.clear();
        }
        say("[xenos times] %llu jobs, %llu commands, %llu resolves: targets %.0f ms, record %.0f ms (textures %.0f, passes and draws %.0f), submit %.0f ms, fence waits %.0f ms, readback %.0f ms, empty submits %.0f ms; "
                     "GPU: uploads %.0f ms, %llu draws %.0f ms, resolves %.0f ms, clears %.0f ms; EDRAM copy regions %llu\n",
                     (unsigned long long)jobs, (unsigned long long)commands, (unsigned long long)resolves, targets, record, rec_textures, rec_draws, gpu, waited, readback, empty_ms,
                     uploads_gpu, (unsigned long long)draws, draws_gpu, resolves_gpu, clears_gpu, (unsigned long long)edram_copies);
        if (whole) {
            const auto now = clock::now();
            if (last_print.set) {
                const double wall = ms(last_print.at, now), busy = batches_gpu - batches_gpu_printed;
                say("[xenos times] the GPU busy %.0f ms of the last %.0f ms (%.0f%%)\n", busy, wall, wall > 0 ? 100.0 * busy / wall : 0.0);
            }
            last_print = {now, true};
            batches_gpu_printed = batches_gpu;
        }
        if (phases) {
            static const char *names[] = {"other", "passes", "clears", "EDRAM copies", "copies into resolves' pictures and buffers", "encodes", "decodes", "uploads"};
            say("[xenos phases] GPU by kind since the last:");
            for (u32 k = 0; k < 8; ++k) say(" %s %.0f ms (%llu)", names[k], phase_ms[k], (unsigned long long)phase_n[k]);
            say("; passes ended by a resolve %llu, a decode %llu, an EDRAM sync %llu, other targets %llu, the batch's end %llu, "
                         "a part's end %llu\n",
                         (unsigned long long)pass_ends[0], (unsigned long long)pass_ends[1], (unsigned long long)pass_ends[2],
                         (unsigned long long)pass_ends[3], (unsigned long long)pass_ends[4], (unsigned long long)pass_ends[5]);
            pass_ends.fill(0);
            say("[xenos phases]   decodes from a resolve's GPU copy: %llu, %llu of them a key an earlier batch decoded\n",
                         (unsigned long long)decodes_n, (unsigned long long)decodes_repeat);
            if (census_on) {
                const auto &k = census_counts;
                say("[xenos encode census] encodes %llu, kept %llu, kept and replaced unread %llu; reads: decodes %llu, display %llu, releases %llu\n",
                             (unsigned long long)k[0], (unsigned long long)k[1], (unsigned long long)k[2], (unsigned long long)k[3],
                             (unsigned long long)k[4], (unsigned long long)k[5]);
            }
            decodes_n = decodes_repeat = 0;
            {
                std::vector<std::pair<u64, std::tuple<u32, u32, u32, u32>>> by;
                for (const auto &[k, n] : decode_shapes) by.emplace_back(n, k);
                std::sort(by.rbegin(), by.rend());
                say("[xenos phases]   their shapes (format width x height, tiled):");
                for (size_t i = 0; i < by.size() && i < 10; ++i)
                    say(" %u %ux%u%s %llu;", std::get<0>(by[i].second), std::get<1>(by[i].second), std::get<2>(by[i].second),
                                 std::get<3>(by[i].second) ? " t" : "", (unsigned long long)by[i].first);
                say("\n");
                decode_shapes.clear();
            }
            std::vector<std::pair<double, std::tuple<u32, u32, u32, u32, u32>>> top;
            for (const auto &[key, v] : pass_ms) top.emplace_back(v.first, key);
            std::sort(top.rbegin(), top.rend());
            for (size_t i = 0; i < top.size() && i < 16; ++i) {
                const auto &[w, h, samples, formats, draws] = top[i].second;
                const auto &v = pass_ms[top[i].second];
                static const char *what[] = {"pass", "clear", "EDRAM copy into"};
                say("[xenos phases]   %s %ux%u x%u formats %08x, %u %s: %.1f ms in %llu (%.3f ms each)\n", what[std::min(w >> 16, 2u)],
                             w & 0xffff, h, samples, formats, draws, w >> 16 == 2 ? "regions" : "draws", v.first, (unsigned long long)v.second,
                             v.first / double(v.second));
            }
            phase_ms.fill(0);
            phase_n.fill(0);
            pass_ms.clear();
        }
        std::fwrite(report.data(), 1, report.size(), stderr);
    }
} times;
// At teardown: the jobs since the last report (every 500), so a replay's few are reported too (a benchmark).
void print_phase_times() {
    if (times.phases || (times.on && (times.jobs % 500 || times.quiet))) times.print();
}
} // namespace

// A replay's passes over its dump (XBOX360_REPLAY_REPEAT, a benchmark with the GPU warm): the timing report
// once a pass, begun again after each (the last at teardown).
void xenos_render_times_quiet() { times.quiet = true; }
void xenos_render_times_pass(unsigned pass) {
    if (!times.on) return;
    std::fprintf(stderr, "[xenos times] replay pass %u:\n", pass);
    times.print();
}

namespace {
// An EDRAM tile's size in a target's pixels: 80x16 samples of 32 bits; 2x MSAA's samples are two
// rows of a pixel (80x8 pixels), 4x's two by two (40x8: Xenia's layout, as documentation). A 64-bit
// target's (16:16:16:16, fixed or float) samples take two 32-bit places each: half as wide.
bool wide_target(bool depth, u32 format) { return !depth && (format == 5 || format == 7 || format == 0xf); }
u32 tile_width(u32 msaa, bool wide) { return (msaa == 2 ? 40 : 80) >> (wide ? 1 : 0); }
u32 tile_height(u32 msaa) { return msaa ? 8 : 16; }
} // namespace

VkRenderPass xenos_renderer::colour_pass(VkFormat format, u32 msaa) {
    if (const auto found = colour_passes.find({format, msaa}); found != colour_passes.end()) return found->second;
    VkAttachmentDescription a{};
    a.format = format;
    a.samples = samples_of(msaa);
    a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a.initialLayout = a.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &ref;
    // As pass_for's: after and before the attachments' other uses and copies.
    constexpr VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    constexpr VkAccessFlags access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    VkSubpassDependency dependencies[2]{};
    dependencies[0] = {VK_SUBPASS_EXTERNAL, 0, stages | VK_PIPELINE_STAGE_TRANSFER_BIT, stages, access | VK_ACCESS_TRANSFER_WRITE_BIT, access, 0};
    dependencies[1] = {0, VK_SUBPASS_EXTERNAL, stages, stages | VK_PIPELINE_STAGE_TRANSFER_BIT, access, access | VK_ACCESS_TRANSFER_READ_BIT, 0};
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = 1;
    rpi.pAttachments = &a;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &subpass;
    rpi.dependencyCount = 2;
    rpi.pDependencies = dependencies;
    VkRenderPass pass{};
    if (vkCreateRenderPass(device, &rpi, nullptr, &pass) != VK_SUCCESS) return VK_NULL_HANDLE;
    return colour_passes[{format, msaa}] = pass;
}

void xenos_renderer::copies_ahead() {
    if (test_env("XBOX360_COPIES_AHEAD") && test_env("XBOX360_COPIES_AHEAD")[0] == '0') return;
    const auto start = std::chrono::steady_clock::now();
    std::vector<VkFormat> colours;
    for (u32 format = 0; format < 16; ++format)
        if (const VkFormat host = color_format(format); std::ranges::find(colours, host) == colours.end()) colours.push_back(host);
    u32 made = 0;
    for (const u32 msaa : {0u, 1u, 2u})
        for (const bool source_ms : {false, true})
            for (const bool other_kind : {false, true}) {
                made += copy_pipeline(true, msaa, VK_FORMAT_UNDEFINED, source_ms, other_kind) != VK_NULL_HANDLE;
                if (stencil_by_bits) made += copy_pipeline(true, msaa, VK_FORMAT_UNDEFINED, source_ms, other_kind, true) != VK_NULL_HANDLE;
                for (const VkFormat colour : colours) made += copy_pipeline(false, msaa, colour, source_ms, other_kind) != VK_NULL_HANDLE;
            }
    copy_pipelines_late = copy_pipelines_late_ns = 0;
    copies_made_ahead = true;
    job_now.copies = job_now.copies_ns = 0;
    std::fprintf(stderr, "[xenos] the %u pipelines that copy between targets built in %.0f ms, before the machine starts\n", made,
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
}

VkPipeline xenos_renderer::copy_pipeline(bool depth, u32 msaa, VkFormat format, bool source_ms, bool other_kind, bool stencil_bit) {
    const bool by_bits = depth && stencil_by_bits;
    const auto key = std::make_tuple(depth, msaa, depth ? VK_FORMAT_UNDEFINED : format, source_ms, other_kind, stencil_bit, by_bits);
    if (const auto found = copy_pipelines.find(key); found != copy_pipelines.end()) return found->second;
    const auto made_from = std::chrono::steady_clock::now();
    const VkRenderPass pass = depth ? pass_for(formats{}, msaa) : colour_pass(format, msaa);
    if (!pass) return VK_NULL_HANDLE;
    const bool ms = msaa != 0;
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, copy_modules[0], "main", nullptr};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT,
                 copy_modules[1 + (by_bits ? (other_kind ? 20 : 16) : depth ? (other_kind ? 12 : 4) : other_kind ? 8 : 0) + (ms ? 2 : 0) + (source_ms ? 1 : 0)], "main", nullptr};
    VkPipelineVertexInputStateCreateInfo vertex{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1.0f;
    // Each sample its own invocation (the shader reads gl_SampleID): the source's same sample.
    VkPipelineMultisampleStateCreateInfo multisample = multisample_of(vk, msaa);
    multisample.sampleShadingEnable = ms ? VK_TRUE : VK_FALSE;
    multisample.minSampleShading = 1.0f;
    // Depth and stencil written as they come (the stencil exported), whatever is there.
    VkPipelineDepthStencilStateCreateInfo depth_stencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    if (depth) {
        depth_stencil.depthTestEnable = depth_stencil.depthWriteEnable = VK_TRUE;
        depth_stencil.depthCompareOp = VK_COMPARE_OP_ALWAYS;
        depth_stencil.stencilTestEnable = VK_TRUE;
        depth_stencil.front = {VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_COMPARE_OP_ALWAYS, 0xff, 0xff, 0};
        // By bits: the depth's draw puts the stencil at 0 (the reference above); a bit's leaves the depth, its write mask set at the draw.
        if (by_bits && stencil_bit) depth_stencil.depthWriteEnable = VK_FALSE, depth_stencil.front.reference = 0xff;
        depth_stencil.back = depth_stencil.front;
    }
    VkPipelineColorBlendAttachmentState attachment{};
    attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = depth ? 0 : 1;
    blend.pAttachments = &attachment;
    const VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = by_bits && stencil_bit ? 3 : 2;
    dynamic.pDynamicStates = dynamic_states;
    VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gi.stageCount = 2;
    gi.pStages = stages;
    gi.pVertexInputState = &vertex;
    gi.pInputAssemblyState = &assembly;
    gi.pViewportState = &viewport;
    gi.pRasterizationState = &raster;
    gi.pMultisampleState = &multisample;
    gi.pDepthStencilState = &depth_stencil;
    gi.pColorBlendState = &blend;
    gi.pDynamicState = &dynamic;
    gi.layout = copy_layout;
    gi.renderPass = pass;
    VkPipeline p{};
    // XBOX360_STENCIL_BY_BITS, a test: 2 takes the export's pipelines as refused, 3 as made but null.
    static const char refuse_export = test_env("XBOX360_STENCIL_BY_BITS") ? test_env("XBOX360_STENCIL_BY_BITS")[0] : '\0';
    const bool refuse = depth && !by_bits && (refuse_export == '2' || refuse_export == '3');
    const VkResult r = refuse ? refuse_export == '2' ? VK_ERROR_UNKNOWN : VK_SUCCESS : vkCreateGraphicsPipelines(device, pipeline_cache, 1, &gi, nullptr, &p);
    // (A success and no pipeline is a refusal too: by all signs what Intel's driver on Windows answers for the export's.)
    if (r != VK_SUCCESS || !p) {
        p = VK_NULL_HANDLE;
        std::fprintf(stderr, "[xenos renderer] a copy's pipeline refused (%d%s): %s, msaa %u, source %s, %s\n", static_cast<int>(r), r == VK_SUCCESS ? ", a null handle" : "",
                     depth ? by_bits ? "depth, its stencil by bits" : "depth, its stencil exported" : "colour", msaa, source_ms ? "multisampled" : "single",
                     other_kind ? "of the other kind" : "of its kind");
        // A device may list the export and refuse a pipeline with it (Intel's on Windows): by bits from here on (draw_copies
        // takes its pipelines anew).
        if (depth && !by_bits) stencil_by_bits = true;
    }
    const u64 took = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - made_from).count());
    ++copy_pipelines_late, copy_pipelines_late_ns += took;
    ++job_now.copies, job_now.copies_ns += took;
    // (One made at a copy after those made ahead, each said: there should be none.)
    if (copies_made_ahead)
        std::fprintf(stderr, "[xenos] a pipeline that copies between targets made at its copy, %.1f ms: %s, msaa %u, host format %u, source %s, %s%s\n", static_cast<double>(took) / 1e6,
                     depth ? "depth" : "colour", msaa, static_cast<unsigned>(format), source_ms ? "multisampled" : "single", other_kind ? "of the other kind" : "of its kind",
                     stencil_bit ? ", a stencil bit" : "");
    return copy_pipelines[key] = p;
}

VkImageView xenos_renderer::stencil_view(const target &t) {
    if (const auto found = stencil_views.find(t.img.handle); found != stencil_views.end()) return found->second;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = t.img.handle;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = t.img.format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1};
    VkImageView view{};
    if (vkCreateImageView(device, &vi, nullptr, &view) != VK_SUCCESS) return VK_NULL_HANDLE;
    return stencil_views[t.img.handle] = view;
}

void xenos_renderer::phase(phase_note next) {
    if (!phase_pool || 2 + phase_notes.size() >= PHASE_QUERIES) return;
    vkCmdWriteTimestamp(phase_cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, phase_pool, static_cast<u32>(2 + phase_notes.size()));
    phase_notes.push_back(phase_now);
    phase_now = next;
}

bool xenos_renderer::whole_tiles(const target &t, const pixel_rect &area) {
    const i32 tw = static_cast<i32>(tile_width(t.msaa, wide_target(t.depth, t.format))), th = static_cast<i32>(tile_height(t.msaa));
    if (area.x0 < 0 || area.y0 < 0 || area.x1 <= area.x0 || area.y1 <= area.y0) return false;
    return !(area.x0 % tw) && !(area.y0 % th) && (!(area.x1 % tw) || area.x1 >= static_cast<i32>(t.width)) && (!(area.y1 % th) || area.y1 >= static_cast<i32>(t.height));
}

void xenos_renderer::fill_tiles(const target &t, const pixel_rect &area, const edram_fill &f) {
    const u32 tw = tile_width(t.msaa, wide_target(t.depth, t.format)), th = tile_height(t.msaa), per_row = (t.pitch + tw - 1) / tw;
    const u32 x1 = std::min(static_cast<u32>(area.x1), t.width), y1 = std::min(static_cast<u32>(area.y1), t.height);
    u64 marked = 0;
    target *loser = nullptr;
    for (u32 ty = static_cast<u32>(area.y0) / th; ty * th < y1; ++ty)
        for (u32 tx = static_cast<u32>(area.x0) / tw; tx * tw < x1 && tx < per_row; ++tx) {
            const u32 k = (t.base + ty * per_row + tx) % EDRAM_TILES;
            const u64 from = edram_owner[k];
            if (from && from != FILLED && from != marked) {
                if (const auto lost = targets.find(from); lost != targets.end()) lost->second.synced_at = 0, loser = &lost->second;
                else loser = nullptr;
                marked = from;
            }
            if (loser && from == marked && loser->words_tiles) loser->word_tile(k, false);
            edram_owner[k] = FILLED;
            edram_fills[k] = f;
            forget_owed(k);
        }
}

template <typename F>
bool xenos_renderer::fill_half(VkCommandBuffer cb, const target &t, const pixel_rect &area, VkImageAspectFlags aspect, const edram_fill &half, F &&end_pass) {
    const bool depth = aspect == VK_IMAGE_ASPECT_DEPTH_BIT;
    const u32 kept_bits = depth ? 0xffu : ~0xffu;
    if (!whole_tiles(t, area)) return false;
    const u32 tw = tile_width(t.msaa, false), th = tile_height(t.msaa), per_row = (t.pitch + tw - 1) / tw;
    const u32 x1 = std::min(static_cast<u32>(area.x1), t.width), y1 = std::min(static_cast<u32>(area.y1), t.height);
    const auto each = [&](const auto &f) {
        for (u32 ty = static_cast<u32>(area.y0) / th; ty * th < y1; ++ty)
            for (u32 tx = static_cast<u32>(area.x0) / tw; tx * tw < x1 && tx < per_row; ++tx)
                if (!f((t.base + ty * per_row + tx) % EDRAM_TILES)) return false;
        return true;
    };
    u64 known = 0;
    if (!each([&](u32 k) {
            const u64 from = edram_owner[k];
            if (from == FILLED) return edram_fills[k].depth;
            if (from == known) return from != 0;
            const auto it = targets.find(from);
            if (it == targets.end() || !it->second.depth) return false;
            known = from;
            return true;
        }))
        return false;
    std::map<u64, std::vector<VkRect2D>> rects;
    each([&](u32 k) {
        const u64 from = edram_owner[k];
        if (from == FILLED) {
            edram_fill &f = edram_fills[k];
            if (depth) f.z = half.z;
            else f.stencil = half.stencil;
            f.raw[0] = f.raw[1] = (f.raw[0] & kept_bits) | (half.raw[0] & ~kept_bits);
            return true;
        }
        target &u = targets.find(from)->second;
        if (depth && u.words_tiles) u.word_tile(k, false);
        const u32 utw = tile_width(u.msaa, false), uth = tile_height(u.msaa), u_row = (u.pitch + utw - 1) / utw, at = (k + EDRAM_TILES - u.base % EDRAM_TILES) % EDRAM_TILES;
        const u32 ux = at % u_row * utw, uy = at / u_row * uth;
        if (ux >= u.width || uy >= u.height) return true;
        const VkRect2D r{{static_cast<i32>(ux), static_cast<i32>(uy)}, {std::min(utw, u.width - ux), std::min(uth, u.height - uy)}};
        auto &list = rects[from];
        if (!list.empty() && list.back().offset.y == r.offset.y && list.back().offset.x + static_cast<i32>(list.back().extent.width) == r.offset.x)
            list.back().extent.width += r.extent.width;
        else list.push_back(r);
        return true;
    });
    for (auto &[key, list] : rects) {
        target &u = targets.find(key)->second;
        std::vector<VkClearRect> at; // (rows of one span joined)
        for (const VkRect2D &r : list) {
            const auto above = std::find_if(at.begin(), at.end(), [&](const VkClearRect &p) {
                return p.rect.offset.x == r.offset.x && p.rect.extent.width == r.extent.width && p.rect.offset.y + static_cast<i32>(p.rect.extent.height) == r.offset.y;
            });
            if (above != at.end()) above->rect.extent.height += r.extent.height;
            else at.push_back({r, 0, 1});
        }
        VkExtent2D extent{u.width, u.height};
        const VkFramebuffer fb = own_framebuffer(u, extent);
        if (!fb) {
            report_unmodelled("xenos renderer", "a depth target's own framebuffer could not be made: its depth or stencil not cleared");
            continue;
        }
        end_pass();
        phase(phase_note{PHASE_CLEAR, static_cast<u8>(u.samples), static_cast<u16>(u.width), static_cast<u16>(u.height), static_cast<u32>(at.size()), u.img.format});
        VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rbi.renderPass = pass_for(formats{}, u.msaa);
        rbi.framebuffer = fb;
        rbi.renderArea = {{0, 0}, extent};
        vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        VkClearAttachment a{aspect, 0, {}};
        fill_value(u, half, a.clearValue);
        if (depth && u.depth_format != t.depth_format) { // (the same word, read in this one's format)
            const u32 d = half.raw[0] >> 8;
            a.clearValue.depthStencil.depth = u.depth_format ? std::min(1.0f, from_20e4(d)) : static_cast<float>(d) / 16777215.0f;
        }
        vkCmdClearAttachments(cb, 1, &a, static_cast<u32>(at.size()), at.data());
        vkCmdEndRenderPass(cb);
        phase(PHASE_OTHER);
    }
    ++(depth ? depth_fills : stencil_fills);
    return true;
}

bool xenos_renderer::colour_fill(u32 format, const std::array<float, 4> &v, edram_fill &f) const {
    f = {};
    f.format = format;
    const auto clamped = [](float x, float lo, float hi) { return std::isnan(x) ? 0.0f : std::clamp(x, lo, hi); };
    const auto unorm = [&](float x, float most) { return static_cast<u32>(std::nearbyint(clamped(x, 0.0f, 1.0f) * most)); };
    const auto each = [&](auto &&of) { for (u32 i = 0; i < 4; ++i) f.v[i] = of(v[i]); };
    switch (format) {
        case 0:
            each([&](float x) { return clamped(x, 0.0f, 1.0f); });
            for (u32 i = 0; i < 4; ++i) f.raw[0] |= unorm(v[i], 255.0f) << (8 * i);
            break;
        case 1: // gamma: its curve's two ends alone
            for (u32 i = 0; i < 3; ++i)
                if (v[i] != 0.0f && v[i] != 1.0f) return false;
            each([&](float x) { return clamped(x, 0.0f, 1.0f); });
            for (u32 i = 0; i < 4; ++i) f.raw[0] |= unorm(v[i], 255.0f) << (8 * i);
            break;
        case 2:
            each([&](float x) { return clamped(x, 0.0f, 1.0f); });
            f.raw[0] = unorm(v[0], 1023.0f) | unorm(v[1], 1023.0f) << 10 | unorm(v[2], 1023.0f) << 20 | unorm(v[3], 3.0f) << 30;
            break;
        case 3: case 0xc:
            each([&](float x) { return clamped(x, 0.0f, 31.875f); });
            for (u32 i = 0; i < 3; ++i) {
                u32 bits = 0;
                while (bits < 1023 && from_7e3(bits) < f.v[i]) ++bits;
                if (from_7e3(bits) != f.v[i]) return false; // (a value of its steps only)
                f.raw[0] |= bits << (10 * i);
            }
            f.raw[0] |= unorm(v[3], 3.0f) << 30;
            break;
        case 4: case 5: {
            each([&](float x) { return clamped(x, -32.0f, 32.0f); });
            u16 h[4];
            for (u32 i = 0; i < 4; ++i) h[i] = static_cast<u16>(static_cast<i16>(std::nearbyint(f.v[i] / 32.0f * 32767.0f)));
            f.raw = {h[0] | u32{h[1]} << 16, h[2] | u32{h[3]} << 16};
        } break;
        case 6: case 7: {
            f.v = v;
            u32 h[4];
            for (u32 i = 0; i < 4; ++i) h[i] = float_to_half(v[i]);
            f.raw = {h[0] | h[1] << 16, h[2] | h[3] << 16};
        } break;
        case 0xe: f.v = v, f.raw[0] = std::bit_cast<u32>(v[0]); break;
        case 0xf: f.v = v, f.raw = {std::bit_cast<u32>(v[0]), std::bit_cast<u32>(v[1])}; break;
        default: return false;
    }
    if (!wide_target(false, format)) f.raw[1] = f.raw[0];
    return true;
}

bool xenos_renderer::fill_value(const target &t, const edram_fill &f, VkClearValue &value) const {
    value = {};
    if (t.depth && f.depth) {
        value.depthStencil = {f.z, f.stencil};
        return true;
    }
    if (!t.depth && !f.depth && t.format == f.format) {
        std::copy(f.v.begin(), f.v.end(), value.color.float32);
        return true;
    }
    if (!(wide_target(t.depth, t.format)) && f.raw[0] != f.raw[1]) return false; // (its two words by turns)
    const u32 lo = f.raw[0], hi = f.raw[1];
    if (t.depth) {
        value.depthStencil = {t.depth_format ? std::min(1.0f, from_20e4(lo >> 8)) : static_cast<float>(lo >> 8) / 16777215.0f, lo & 0xff};
        return true;
    }
    float *const v = value.color.float32;
    switch (t.format) {
        case 0:
            for (u32 i = 0; i < 4; ++i) v[i] = static_cast<float>((lo >> (8 * i)) & 0xff) / 255.0f;
            return true;
        case 1:
            for (u32 i = 0; i < 4; ++i) {
                const float g = static_cast<float>((lo >> (8 * i)) & 0xff);
                // (xenos_gamma_to_linear's curve, for a target that holds linear values.)
                v[i] = i == 3 || !gamma_as_linear ? g / 255.0f : g < 64.0f ? g / 1024.0f : g < 96.0f ? (g - 32.0f) / 512.0f : g < 192.0f ? (g - 64.0f) / 256.0f : (g - 128.0f) / 128.0f;
            }
            return true;
        case 2: case 3: case 0xc:
            for (u32 i = 0; i < 3; ++i) v[i] = t.format == 2 ? static_cast<float>((lo >> (10 * i)) & 0x3ff) / 1023.0f : from_7e3((lo >> (10 * i)) & 0x3ff);
            v[3] = static_cast<float>(lo >> 30) / 3.0f;
            return true;
        case 4: case 5:
            for (u32 i = 0; i < 4; ++i) v[i] = std::max(-1.0f, static_cast<i16>((i < 2 ? lo : hi) >> (16 * (i & 1))) / 32767.0f) * 32.0f;
            return true;
        case 6: case 7:
            for (u32 i = 0; i < 4; ++i) v[i] = half_to_float(static_cast<u16>((i < 2 ? lo : hi) >> (16 * (i & 1))));
            return true;
        case 0xe: v[0] = std::bit_cast<float>(lo); return true;
        case 0xf: v[0] = std::bit_cast<float>(lo), v[1] = std::bit_cast<float>(hi); return true;
        default: return false;
    }
}

VkRenderPass xenos_renderer::clearing_pass(const target &t) {
    const std::pair key{t.depth ? VK_FORMAT_UNDEFINED : t.img.format, t.msaa};
    if (const auto found = clearing_passes.find(key); found != clearing_passes.end()) return found->second;
    const VkImageLayout layout = t.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkAttachmentDescription a{};
    a.format = t.depth ? depth_format : t.img.format;
    a.samples = t.samples;
    a.loadOp = a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    a.storeOp = a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.initialLayout = a.finalLayout = layout;
    const VkAttachmentReference ref{0, layout};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    if (t.depth) subpass.pDepthStencilAttachment = &ref;
    else subpass.colorAttachmentCount = 1, subpass.pColorAttachments = &ref;
    constexpr VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                            VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    constexpr VkAccessFlags access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                     VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    const VkSubpassDependency dependencies[2] = {
        {VK_SUBPASS_EXTERNAL, 0, stages | VK_PIPELINE_STAGE_TRANSFER_BIT, stages, access | VK_ACCESS_TRANSFER_WRITE_BIT, access, 0},
        {0, VK_SUBPASS_EXTERNAL, stages, stages | VK_PIPELINE_STAGE_TRANSFER_BIT, access, access | VK_ACCESS_TRANSFER_READ_BIT, 0}};
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = 1;
    rpi.pAttachments = &a;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &subpass;
    rpi.dependencyCount = 2;
    rpi.pDependencies = dependencies;
    VkRenderPass pass{};
    if (vkCreateRenderPass(device, &rpi, nullptr, &pass) != VK_SUCCESS) return VK_NULL_HANDLE;
    return clearing_passes[key] = pass;
}

bool xenos_renderer::clear_filled(VkCommandBuffer cb, const target &t, const std::vector<std::pair<edram_fill, std::vector<VkRect2D>>> &fills) {
    const VkImageLayout kept = t.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkAccessFlags kept_access = t.depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                                              : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    const VkPipelineStageFlags kept_stage = t.depth ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                                                    : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    const VkImageAspectFlags aspect = t.depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    VkClearValue value{};
    // The whole image: a clear of it (a GPU with compressed targets marks it so and writes no pixel), or the pass below
    // (fill_in_pass).
    bool whole = false;
    if (fills.size() == 1 && fills[0].second.size() == 1) {
        const VkRect2D &r = fills[0].second[0];
        whole = !r.offset.x && !r.offset.y && r.extent.width >= t.width && r.extent.height >= t.height;
        if (whole && !fill_in_pass) {
            if (!fill_value(t, fills[0].first, value)) return false;
            target_barrier(cb, t, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kept_access, VK_ACCESS_TRANSFER_WRITE_BIT, kept_stage,
                    VK_PIPELINE_STAGE_TRANSFER_BIT);
            const VkImageSubresourceRange all{aspect, 0, 1, 0, 1};
            if (t.depth) vkCmdClearDepthStencilImage(cb, t.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value.depthStencil, 1, &all);
            else vkCmdClearColorImage(cb, t.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value.color, 1, &all);
            target_barrier(cb, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kept, VK_ACCESS_TRANSFER_WRITE_BIT, kept_access, VK_PIPELINE_STAGE_TRANSFER_BIT, kept_stage);
            ++fill_clears_whole;
            return true;
        }
    }
    VkExtent2D extent{t.width, t.height};
    const VkFramebuffer fb = own_framebuffer(t, extent);
    if (!fb) return false;
    i32 x0 = static_cast<i32>(t.width), y0 = static_cast<i32>(t.height), x1 = 0, y1 = 0;
    for (const auto &[f, rects] : fills)
        for (const VkRect2D &r : rects) {
            x0 = std::min(x0, r.offset.x), y0 = std::min(y0, r.offset.y);
            x1 = std::max(x1, r.offset.x + static_cast<i32>(r.extent.width)), y1 = std::max(y1, r.offset.y + static_cast<i32>(r.extent.height));
        }
    // (A whole fill's rectangle may reach past the target.)
    if (whole) x0 = y0 = 0, x1 = static_cast<i32>(t.width), y1 = static_cast<i32>(t.height);
    VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rbi.renderPass = t.depth ? pass_for(formats{}, t.msaa) : colour_pass(t.img.format, t.msaa);
    rbi.framebuffer = fb;
    rbi.renderArea = {{x0, y0}, {static_cast<u32>(x1 - x0), static_cast<u32>(y1 - y0)}};
    // XBOX360_LOAD_CLEAR=0 (a test's): a whole one by a rectangle within the pass too.
    static const bool by_load = !(test_env("XBOX360_LOAD_CLEAR") && test_env("XBOX360_LOAD_CLEAR")[0] == '0');
    if (const VkRenderPass clearing = whole && by_load ? clearing_pass(t) : VK_NULL_HANDLE; clearing && extent.width == t.width && extent.height == t.height) {
        if (!fill_value(t, fills[0].first, value)) return false;
        rbi.renderPass = clearing;
        rbi.clearValueCount = 1;
        rbi.pClearValues = &value;
        vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdEndRenderPass(cb);
        ++fill_clears_whole;
        return true;
    }
    vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    bool all_held = true;
    for (const auto &[f, rects] : fills) {
        VkClearAttachment a{aspect, 0, {}};
        if (!fill_value(t, f, a.clearValue)) {
            all_held = false;
            continue;
        }
        std::vector<VkClearRect> at;
        for (const VkRect2D &r : rects) at.push_back({r, 0, 1});
        if (whole) at = {{{{0, 0}, {t.width, t.height}}, 0, 1}};
        vkCmdClearAttachments(cb, 1, &a, static_cast<u32>(at.size()), at.data());
    }
    vkCmdEndRenderPass(cb);
    ++(whole ? fill_clears_whole : fill_clears);
    return all_held;
}

VkFramebuffer xenos_renderer::own_framebuffer(const target &t, VkExtent2D &extent) {
    if (t.depth) {
        std::string error;
        return framebuffer_for(colors{}, t, extent, error);
    }
    // The colour target alone (no depth target of its size is at hand).
    std::array<VkImage, 5> key{};
    key[0] = t.img.handle;
    if (const auto found = framebuffers.find(key); found != framebuffers.end()) return found->second;
    const VkRenderPass pass = colour_pass(t.img.format, t.msaa);
    if (!pass) return VK_NULL_HANDLE;
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = pass;
    fi.attachmentCount = 1;
    fi.pAttachments = &t.img.view;
    fi.width = t.width;
    fi.height = t.height;
    fi.layers = 1;
    VkFramebuffer fb{};
    if (vkCreateFramebuffer(device, &fi, nullptr, &fb) != VK_SUCCESS) return VK_NULL_HANDLE;
    return framebuffers[key] = fb;
}

void xenos_renderer::owe_tiles(target &surface, target &owner, const pixel_rect &r, bool held) {
    for (const u32 k : view_tiles) {
        if (!edram_owed[k]) ++edram_owed_tiles;
        edram_owed[k] = surface.key;
        edram_owed_held[k] = held;
    }
    const auto [at, fresh] = owed_rects.try_emplace(surface.key, r);
    if (!fresh) at->second = {std::min(at->second.x0, r.x0), std::min(at->second.y0, r.y0), std::max(at->second.x1, r.x1), std::max(at->second.y1, r.y1)};
    // (Neither's next sync by its synced rectangle alone: the owner's meets the tiles, the surface's does not hold them.)
    owner.synced_at = 0;
    surface.synced_at = 0;
    ++owed_marked;
}

// The trip a view's resolve left owed (edram_owed): the surface takes its owed tiles, by the copy the resolve would have
// made (those it holds already, as they are), and whoever needs them next has them from it.
template <typename F>
void xenos_renderer::settle_owed(VkCommandBuffer cb, u64 surface, F &&end_pass) {
    const auto found = targets.find(surface);
    const auto rect = owed_rects.find(surface);
    if (found == targets.end() || rect == owed_rects.end()) {
        for (u32 k = 0; k < EDRAM_TILES; ++k)
            if (edram_owed[k] == surface) forget_owed(k);
        if (rect != owed_rects.end()) owed_rects.erase(rect);
        return;
    }
    target &s = found->second;
    const pixel_rect r = rect->second;
    owed_rects.erase(rect);
    const u32 tw = tile_width(s.msaa, wide_target(s.depth, s.format)), th = tile_height(s.msaa), per_row = (s.pitch + tw - 1) / tw;
    if (!per_row) return;
    // The rectangle's other tiles are not the surface's to take: its own for the walk, then their owners' again.
    std::vector<std::pair<u32, u64>> aside;
    bool carry = false;
    u64 marked = 0;
    for (u32 ty = static_cast<u32>(r.y0) / th; ty * th < static_cast<u32>(r.y1); ++ty)
        for (u32 tx = static_cast<u32>(r.x0) / tw; tx * tw < static_cast<u32>(r.x1) && tx < per_row; ++tx) {
            const u32 k = (s.base + ty * per_row + tx) % EDRAM_TILES;
            const u64 from = edram_owner[k];
            if (edram_owed[k] != surface) {
                if (from != s.key) aside.emplace_back(k, from), edram_owner[k] = s.key;
                continue;
            }
            forget_owed(k);
            if (from == s.key) continue;
            if (!edram_owed_held[k]) {
                carry = true;
                continue;
            }
            if (from && from != FILLED && from != marked) {
                if (const auto lost = targets.find(from); lost != targets.end()) lost->second.synced_at = 0;
                marked = from;
            }
            edram_owner[k] = s.key;
        }
    if (carry) {
        const u32 cause = sync_cause;
        sync_cause = 7;
        settling_owed = true;
        s.synced_at = 0;
        edram_sync(cb, s, r.x0, r.y0, r.x1, r.y1, end_pass, pixel_rect{});
        settling_owed = false;
        sync_cause = cause;
        ++owed_carried;
    }
    for (const auto &[k, owner] : aside) edram_owner[k] = owner;
    s.synced_at = 0;
    s.mirror_of = 0;
    ++owed_settled;
}

template <typename F>
void xenos_renderer::edram_sync(VkCommandBuffer cb, target &t, i32 x0, i32 y0, i32 x1, i32 y1, F &&end_pass, pixel_rect over) {
    const u32 tw = tile_width(t.msaa, wide_target(t.depth, t.format)), th = tile_height(t.msaa), per_row = (t.pitch + tw - 1) / tw;
    t.readied = ++readies;
    t.mirror_of = 0;
    x0 = std::clamp(x0, 0, static_cast<i32>(t.width));
    x1 = std::clamp(x1, x0, static_cast<i32>(t.width));
    y0 = std::clamp(y0, 0, static_cast<i32>(t.height));
    y1 = std::clamp(y1, y0, static_cast<i32>(t.height));
    if (x1 <= x0 || y1 <= y0 || !per_row) return;
    // Every tile its own already (none of its tiles taken since it synced a rectangle holding this
    // one: a target that takes a tile marks the one it took it from): nothing to copy. Walking the
    // tiles each draw had been ~9% of the render thread at BioShock Infinite's title screen (its
    // shadow targets 8192 rows tall, 7,000 tiles a draw).
    // XBOX360_DEBUG_FULL_SYNC=1 (a debugging aid): every sync walks its tiles.
    static const bool full_sync = test_env("XBOX360_DEBUG_FULL_SYNC") != nullptr;
    if (!full_sync && t.synced_at == edram_generation && x0 >= t.synced_x0 && y0 >= t.synced_y0 && x1 <= t.synced_x1 && y1 <= t.synced_y1) return;
    // Tiles owed a trip through a view's surface (edram_owed): one written whole here owes nothing; else the trip first.
    if (edram_owed_tiles && !settling_owed) {
        std::vector<u64> surfaces;
        for (u32 ty = static_cast<u32>(y0) / th; ty * th < static_cast<u32>(y1); ++ty)
            for (u32 tx = static_cast<u32>(x0) / tw; tx * tw < static_cast<u32>(x1) && tx < per_row; ++tx) {
                const u32 k = (t.base + ty * per_row + tx) % EDRAM_TILES;
                const u64 s = edram_owed[k];
                if (!s) continue;
                if (static_cast<i32>(tx * tw) >= over.x0 && static_cast<i32>(ty * th) >= over.y0 &&
                    static_cast<i32>(std::min(tx * tw + tw, t.width)) <= over.x1 && static_cast<i32>(std::min(ty * th + th, t.height)) <= over.y1) {
                    forget_owed(k);
                    ++owed_written_over;
                    continue;
                }
                if (std::find(surfaces.begin(), surfaces.end(), s) == surfaces.end()) surfaces.push_back(s);
            }
        for (const u64 s : surfaces) settle_owed(cb, s, end_pass);
    }
    u64 marked = 0;
    // The copies, by the target they come from; those from targets of another MSAA mode.
    std::map<u64, std::vector<VkImageCopy>> copies;
    std::vector<std::pair<edram_fill, std::vector<VkRect2D>>> fills;
    std::set<u64> reinterpreted, from_depth;
    // Sources whose bits go into this target in another encoding: colour_recode's code.
    std::map<u64, u32> recoded;
    // XBOX360_SYNC_TILES=1: each sync's tiles by source, copied and not carried over.
    static const bool tiles_log = test_env("XBOX360_SYNC_TILES") != nullptr;
    std::map<u64, std::pair<u32, u32>> tile_counts;
    const VkImageAspectFlags aspect = t.depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    for (u32 ty = static_cast<u32>(y0) / th; ty * th < static_cast<u32>(y1); ++ty)
        for (u32 tx = static_cast<u32>(x0) / tw; tx * tw < static_cast<u32>(x1) && tx < per_row; ++tx) {
            const u32 k = (t.base + ty * per_row + tx) % EDRAM_TILES;
            const u64 from = edram_owner[k];
            if (from == t.key) continue;
            edram_owner[k] = t.key;
            if (t.words_tiles) t.word_tile(k, false);
            if (!from) continue;
            if (from == FILLED) {
                if (static_cast<i32>(tx * tw) >= over.x0 && static_cast<i32>(ty * th) >= over.y0 &&
                    static_cast<i32>(std::min(tx * tw + tw, t.width)) <= over.x1 && static_cast<i32>(std::min(ty * th + th, t.height)) <= over.y1) {
                    ++tiles_written_over;
                    continue;
                }
                if (tx * tw >= t.width || ty * th >= t.height) continue;
                const edram_fill &f = edram_fills[k];
                if (fills.empty() || !(fills.back().first == f)) {
                    const auto have = std::find_if(fills.begin(), fills.end(), [&](const auto &e) { return e.first == f; });
                    if (have == fills.end()) fills.push_back({f, {}});
                    else if (have != fills.end() - 1) std::iter_swap(have, fills.end() - 1);
                }
                auto &rects = fills.back().second;
                const VkRect2D r{{static_cast<i32>(tx * tw), static_cast<i32>(ty * th)}, {std::min(tw, t.width - tx * tw), std::min(th, t.height - ty * th)}};
                if (!rects.empty() && rects.back().offset.y == r.offset.y && rects.back().offset.x + static_cast<i32>(rects.back().extent.width) == r.offset.x)
                    rects.back().extent.width += r.extent.width;
                else rects.push_back(r);
                continue;
            }
            if (from != marked) {
                // Its synced rectangle no longer all its own.
                if (const auto lost = targets.find(from); lost != targets.end()) lost->second.synced_at = 0;
                marked = from;
            }
            if (static_cast<i32>(tx * tw) >= over.x0 && static_cast<i32>(ty * th) >= over.y0 &&
                static_cast<i32>(std::min(tx * tw + tw, t.width)) <= over.x1 && static_cast<i32>(std::min(ty * th + th, t.height)) <= over.y1) {
                ++tiles_written_over;
                continue;
            }
            const auto found = targets.find(from);
            if (found == targets.end()) continue;
            const bool words_there = found->second.words_tile[k];
            if (words_there) found->second.word_tile(k, false); // (another's now)
            const target &u = found->second;
            // A depth target's samples into an 8:8:8:8 colour target: their bits, by drawing (Direct3D
            // clears a colour target by writing depth and stencil over its EDRAM: BioShock Infinite's
            // light masks, each light's).
            const bool depth_bits = u.depth && word_kind(t) && (u.samples == t.samples || vk->sample_rate_shading);
            // An 8:8:8:8 colour target's samples into a depth target: their bits as depth and stencil,
            // by drawing (the stencil exported). Far Cry 3 puts its depth and stencil back into EDRAM
            // so, drawing them as colour over the depth target's tiles, and its lighting draws only
            // where that stencil is 1; not carried over, the lighting drew nowhere and the cleared
            // EDRAM under it showed white from the cage scene on.
            const bool colour_bits = word_kind(u) && t.depth && (u.samples == t.samples || vk->sample_rate_shading);
            // (A 64-bit target's tiles hold half the samples a 32-bit one's do: between those the
            // bits would have to be reinterpreted, which is not modelled.)
            // Tiles of a colour target of another kind of word (another format, or MSAA mode too): carried
            // over as bits, by drawing (colour_recode).
            const u32 recode = colour_recode(u, t);
            if (!depth_bits && !colour_bits && !recode && (u.depth != t.depth || u.img.format != t.img.format || wide_target(u.depth, u.format) != wide_target(t.depth, t.format) ||
                                (u.samples != t.samples && !vk->sample_rate_shading))) {
                // Each kind of pair said once, always: the source's depth bit, format and MSAA mode, the
                // destination's the same from bit 8; with the first pair's places.
                const u64 pair_kind = u64{u.depth} | u64{u.format & 15} << 1 | u64{u.msaa & 3} << 5 | u64{t.depth} << 8 |
                                      u64{t.format & 15} << 9 | u64{t.msaa & 3} << 13;
                report_unmodelled("xenos renderer", "EDRAM tiles a target of another kind, format, bit width or MSAA mode wrote last: not carried "
                                                    "over (no reinterpretation of its bits modelled; the value: the source's depth bit, format << 1, "
                                                    "MSAA << 5, the destination's the same from bit 8)", pair_kind);
                static std::set<u64> told;
                if (told.insert(pair_kind).second)
                    std::fprintf(stderr, "[xenos sync] not carried over: %s base %u pitch %u msaa %u format %u %ux%u -> %s base %u pitch %u msaa %u format %u %ux%u\n",
                                 u.depth ? "depth" : "colour", u.base, u.pitch, u.msaa, u.format, u.width, u.height, t.depth ? "depth" : "colour",
                                 t.base, t.pitch, t.msaa, t.format, t.width, t.height);
                if (tiles_log) ++tile_counts[from].second;
                // XBOX360_SYNC_LOG: each pair of targets once, with the cause.
                static const bool log = test_env("XBOX360_SYNC_LOG") != nullptr;
                static std::set<std::pair<u64, u64>> logged;
                if (log && logged.emplace(from, t.key).second)
                    std::fprintf(stderr, "[xenos sync] not carried over (cause %u): %s base %u pitch %u msaa %u format %u %ux%u -> %s base %u pitch %u msaa %u format %u %ux%u\n",
                                 sync_cause, u.depth ? "depth" : "colour", u.base, u.pitch, u.msaa, u.format, u.width, u.height,
                                 t.depth ? "depth" : "colour", t.base, t.pitch, t.msaa, t.format, t.width, t.height);
                continue;
            }
            // The two 2:10:10:10 encodings: their 10-bit fields carried over as bits, not values
            // (Dishonored's distortion writes its 7e3 scene's bits back as 2:10:10:10 inside its
            // particles' stencil, then draws on as 7e3).
            if (recode) recoded[from] = recode;
            const u32 utw = tile_width(u.msaa, wide_target(u.depth, u.format)), uth = tile_height(u.msaa), u_row = (u.pitch + utw - 1) / utw;
            const u32 uk = (k + EDRAM_TILES - u.base % EDRAM_TILES) % EDRAM_TILES;
            const u32 ux = uk % u_row * utw, uy = uk / u_row * uth, dx = tx * tw, dy = ty * th;
            if (ux >= u.width || uy >= u.height || dx >= t.width || dy >= t.height) continue;
            VkImageCopy r{};
            r.srcSubresource = r.dstSubresource = {aspect, 0, 0, 1};
            r.dstOffset = {static_cast<i32>(dx), static_cast<i32>(dy), 0};
            if (u.samples == t.samples && !depth_bits && !colour_bits) {
                r.srcOffset = {static_cast<i32>(ux), static_cast<i32>(uy), 0};
                r.extent = {std::min({tw, u.width - ux, t.width - dx}), std::min({th, u.height - uy, t.height - dy}), 1};
            } else {
                // Another MSAA mode over the same tiles (a 4x surface of half the width and height is
                // a single-sampled one's samples, for one): copied by drawing, sample by sample (the
                // copy's draws: xenos_edram_copy.frag). srcOffset holds the sample-space offset, the
                // extent the destination's pixels. A depth source's bits into colour the same way.
                reinterpreted.insert(from);
                if (depth_bits || colour_bits) from_depth.insert(from);
                // Between depth and colour each tile's halves are exchanged (xenos_edram_copy.frag): where the source's
                // width ends inside this tile, the other half of it lies beyond the source's host image, whose EDRAM
                // samples the image does not hold (read clamped to its edge).
                if ((depth_bits || colour_bits) && ux + utw > u.width)
                    report_unmodelled("xenos renderer", "EDRAM depth and colour bits carried over from a tile the source's width ends inside: the "
                                                        "tile's other half (exchanged between depth and colour) lies beyond the source's image, its "
                                                        "samples not held (read clamped to the image's edge; the value: the source's width)", u.width);
                static const bool log = test_env("XBOX360_SYNC_LOG") != nullptr;
                static std::set<std::pair<u64, u64>> logged;
                if (log && logged.emplace(from, t.key).second)
                    std::fprintf(stderr, "[xenos sync] %s carried over (cause %u): %s base %u pitch %u msaa %u format %u %ux%u -> base %u pitch %u msaa %u format %u %ux%u\n",
                                 depth_bits ? "depth's bits into colour" : colour_bits ? "colour's bits into depth" : "another MSAA mode", sync_cause, u.depth ? "depth" : "colour", u.base, u.pitch, u.msaa, u.format, u.width, u.height, t.base, t.pitch,
                                 t.msaa, t.format, t.width, t.height);
                const i32 usx = u.msaa == 2 ? 2 : 1, usy = u.msaa ? 2 : 1, dsx = t.msaa == 2 ? 2 : 1, dsy = t.msaa ? 2 : 1;
                r.srcOffset = {static_cast<i32>(ux) * usx - static_cast<i32>(dx) * dsx, static_cast<i32>(uy) * usy - static_cast<i32>(dy) * dsy, 0};
                const u32 wx = std::min({tw * dsx, (u.width - ux) * usx, (t.width - dx) * dsx}), wy = std::min({th * dsy, (u.height - uy) * usy, (t.height - dy) * dsy});
                r.extent = {wx / dsx, wy / dsy, 1};
                if (!r.extent.width || !r.extent.height) continue;
            }
            if (tiles_log) ++tile_counts[from].first;
            if (t.depth && (colour_bits || words_there)) {
                t.words_at = ++words_clock;
                t.word_tile(k, true);
            }
            // Joined to the region before where both continue it along a row (the source's place
            // less the destination's the same).
            auto &list = copies[from];
            if (!list.empty()) {
                VkImageCopy &p = list.back();
                const bool same_offset = u.samples == t.samples && !depth_bits && !colour_bits ? p.srcOffset.x - p.dstOffset.x == r.srcOffset.x - r.dstOffset.x &&
                                                                     p.srcOffset.y - p.dstOffset.y == r.srcOffset.y - r.dstOffset.y
                                                               : p.srcOffset.x == r.srcOffset.x && p.srcOffset.y == r.srcOffset.y;
                if (same_offset && p.dstOffset.y == r.dstOffset.y && p.extent.height == r.extent.height &&
                    p.dstOffset.x + static_cast<i32>(p.extent.width) == r.dstOffset.x) {
                    p.extent.width += r.extent.width;
                    continue;
                }
            }
            list.push_back(r);
        }
    if (tiles_log)
        for (const auto &[from, n] : tile_counts) {
            const auto found = targets.find(from);
            const target *u = found != targets.end() ? &found->second : nullptr;
            std::fprintf(stderr, "[edram tiles] batch %llu cause %u: into %s fmt %u base %u pitch %u msaa %u rect %d,%d-%d,%d from %s fmt %u base %u pitch %u msaa %u: "
                                 "%u copied%s, %u not carried over\n",
                         static_cast<unsigned long long>(batch_number), sync_cause, t.depth ? "depth" : "colour", t.format, t.base, t.pitch, t.msaa, x0, y0, x1, y1,
                         u && u->depth ? "depth" : "colour", u ? u->format : 0, u ? u->base : 0, u ? u->pitch : 0, u ? u->msaa : 0, n.first,
                         recoded.count(from) ? " (recoded)" : "", n.second);
        }
    t.synced_at = edram_generation;
    t.synced_x0 = x0, t.synced_y0 = y0, t.synced_x1 = x1, t.synced_y1 = y1;
    if (!fills.empty()) {
        // Rows of the same span joined.
        for (auto &[f, rects] : fills) {
            std::vector<VkRect2D> joined;
            for (const VkRect2D &r : rects) {
                const auto above = std::find_if(joined.begin(), joined.end(), [&](const VkRect2D &p) {
                    return p.offset.x == r.offset.x && p.extent.width == r.extent.width && p.offset.y + static_cast<i32>(p.extent.height) == r.offset.y;
                });
                if (above != joined.end()) above->extent.height += r.extent.height;
                else joined.push_back(r);
            }
            rects = std::move(joined);
        }
        end_pass();
        phase(phase_note{PHASE_CLEAR, static_cast<u8>(t.samples), static_cast<u16>(t.width), static_cast<u16>(t.height), static_cast<u32>(fills.size()), t.img.format & 0xffu});
        if (!clear_filled(cb, t, fills))
            report_unmodelled("xenos renderer", "EDRAM tiles a clear filled, used by a target its value has no way known to be held in: left as they were", t.format);
        phase(PHASE_OTHER);
    }
    if (copies.empty()) return;
    // Rows of the same span joined where both continue the one above: a few rectangles, not a
    // region per tile (each region is a copy of its own on Metal).
    for (auto &[from, regions] : copies) {
        std::vector<VkImageCopy> joined;
        const bool other_mode = reinterpreted.count(from) != 0;
        for (const auto &r : regions) {
            bool merged = false;
            for (auto &p : joined)
                if (p.dstOffset.x == r.dstOffset.x && p.extent.width == r.extent.width &&
                    (other_mode ? p.srcOffset.x == r.srcOffset.x && p.srcOffset.y == r.srcOffset.y
                                : p.srcOffset.x == r.srcOffset.x && p.srcOffset.y + static_cast<i32>(p.extent.height) == r.srcOffset.y) &&
                    p.dstOffset.y + static_cast<i32>(p.extent.height) == r.dstOffset.y) {
                    p.extent.height += r.extent.height;
                    merged = true;
                    break;
                }
            if (!merged) joined.push_back(r);
        }
        regions = std::move(joined);
        times.edram_copies += regions.size();
        recording_makeup[3] += static_cast<u32>(regions.size());
        ++recording_makeup[4];
    }
    end_pass();
    {
        u32 regions = 0;
        for (const auto &[from, list] : copies) regions += static_cast<u32>(list.size());
        const u32 from_pitch = targets.find(copies.begin()->first)->second.pitch;
        // XBOX360_SYNC_LOG=n: the first n syncs of 64 regions or more, and the draws that made them.
        static long sync_log = test_env("XBOX360_SYNC_LOG") ? std::atol(test_env("XBOX360_SYNC_LOG")) : 0;
        // XBOX360_SYNC_AFTER_DUMP=n: every sync (of any size) once a draw marked for a target dump has
        // been recorded (XBOX360_TARGET_DUMP, XBOX360_DUMP_VS, XBOX360_ZPD_DUMP), the next n of them.
        static long after_dump = test_env("XBOX360_SYNC_AFTER_DUMP") ? std::atol(test_env("XBOX360_SYNC_AFTER_DUMP")) : 0;
        const bool after = after_dump > 0 && dump_recorded;
        if (after) --after_dump;
        if ((sync_log > 0 && regions >= 64) || after) {
            if (!after) --sync_log;
            std::fprintf(stderr, "[edram sync] into %s base %u pitch %u msaa %u rect %d,%d-%d,%d from pitch %u (base %u): %u regions, cause %u",
                         t.depth ? "depth" : "colour", t.base, t.pitch, t.msaa, x0, y0, x1, y1, from_pitch,
                         targets.find(copies.begin()->first)->second.base, regions, sync_cause);
            if (const X::render_command *c = sync_command) {
                std::fprintf(stderr, "; draw prim %u count %u depthcontrol %08x stencil %08x colour mask %08x vte %08x clip %08x vport %g %g %g %g "
                                     "mode %08x",
                             c->initiator & 0x3f, c->initiator >> 16, c->reg(CTX::RB_DEPTHCONTROL), c->reg(CTX::RB_STENCILREFMASK),
                             c->reg(CTX::RB_COLOR_MASK), c->reg(CTX::PA_CL_VTE_CNTL), c->reg(CTX::PA_CL_CLIP_CNTL),
                             std::bit_cast<float>(c->reg(CTX::PA_CL_VPORT_XSCALE)), std::bit_cast<float>(c->reg(CTX::PA_CL_VPORT_XSCALE + 1)),
                             std::bit_cast<float>(c->reg(CTX::PA_CL_VPORT_XSCALE + 2)), std::bit_cast<float>(c->reg(CTX::PA_CL_VPORT_XSCALE + 3)),
                             c->reg(CTX::RB_MODECONTROL));
            }
            std::fprintf(stderr, "\n");
        }
        phase_note note{PHASE_EDRAM, static_cast<u8>(t.samples), static_cast<u16>(t.width), static_cast<u16>(t.height), regions,
                        (t.img.format & 0xffu) | u32{sync_cause} << 16 | std::min(from_pitch / 16, 255u) << 24};
        phase(note);
    }
    report_unmodelled("xenos renderer", "EDRAM shared: a target's tiles another target at overlapping EDRAM wrote last, copied in before it is used");
    const VkImageLayout kept = t.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkAccessFlags kept_access = t.depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                                              : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    const VkPipelineStageFlags kept_stage = t.depth ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                                                    : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    // Many regions: drawn in one pass, each pixel (each sample) read from its source's place.
    // XBOX360_EDRAM_BLITS=1: copied a region at a time always.
    static const bool blits = test_env("XBOX360_EDRAM_BLITS") != nullptr;
    u32 total = 0;
    for (const auto &[from, regions] : copies) total += static_cast<u32>(regions.size());
    // (What it could not do is said, the first 20 times: "it could not be done" alone told nobody why, on Intel's driver for Windows.)
    const auto cannot = [&](const char *what) {
        static int told = 0;
        if (++told <= 20)
            std::fprintf(stderr, "[xenos sync] a copy into %s base %u pitch %u msaa %u host format %u could not be drawn: %s\n", t.depth ? "depth" : "colour", t.base, t.pitch, t.msaa,
                     static_cast<unsigned>(t.img.format), what);
        return false;
    };
    const auto draw_copies = [&]() -> bool {
        // A pipeline by whether the source's depth goes into colour, and whether it is multisampled.
        VkPipeline pipelines[2][2]{};
        const auto take_pipelines = [&]() -> const char * {
            for (auto &row : pipelines) row[0] = row[1] = VK_NULL_HANDLE;
            for (const auto &[from, regions] : copies) {
                const bool source_ms = targets.find(from)->second.msaa != 0, bits = from_depth.count(from) != 0;
                VkPipeline &p = pipelines[bits][source_ms];
                if (!p && !(p = copy_pipeline(t.depth, t.msaa, t.img.format, source_ms, bits))) return "no pipeline";
                if (t.depth && stencil_by_bits && !copy_pipeline(true, t.msaa, t.img.format, source_ms, bits, true)) return "no pipeline for the stencil's bits";
            }
            return nullptr;
        };
        const bool by_bits_before = stencil_by_bits;
        const char *refused = take_pipelines();
        if (refused && stencil_by_bits != by_bits_before) refused = take_pipelines();
        if (refused) return cannot(refused);
        VkExtent2D extent{t.width, t.height};
        const VkFramebuffer fb = own_framebuffer(t, extent);
        if (!fb) return cannot("no framebuffer");
        buffer list;
        if (!make_buffer(VkDeviceSize{total} * 32, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, list)) return cannot("no buffer");
        recording_made->buffers.push_back(list);
        // A source's layouts and accesses as it is kept and as it is read (a depth source of a colour
        // target's: its own).
        const auto readable_of = [](const target &u) {
            return u.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        };
        // Each source's set and regions (instances first to first + count).
        struct source_draw {
            const target *u;
            VkDescriptorSet set;
            u32 first, count;
        };
        std::vector<source_draw> sources;
        i32 *words = static_cast<i32 *>(list.mapped);
        u32 at = 0;
        i32 bx0 = static_cast<i32>(t.width), by0 = static_cast<i32>(t.height), bx1 = 0, by1 = 0;
        for (const auto &[from, regions] : copies) {
            const target &u = targets.find(from)->second;
            VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            dai.descriptorPool = recording_pool;
            dai.descriptorSetCount = 1;
            dai.pSetLayouts = &copy_set_layout;
            VkDescriptorSet set{};
            if (vkAllocateDescriptorSets(device, &dai, &set) != VK_SUCCESS) return cannot("no descriptor set");
            const VkImageView second = u.depth ? stencil_view(u) : u.img.view;
            if (!second) return cannot("no view of the stencil");
            const VkImageLayout readable = readable_of(u);
            const VkDescriptorImageInfo images[2] = {{vk->sampler_nearest, u.img.view, readable}, {vk->sampler_nearest, second, readable}};
            const VkDescriptorBufferInfo regions_info{list.handle, 0, VK_WHOLE_SIZE};
            VkWriteDescriptorSet writes[3]{};
            for (u32 i = 0; i < 3; ++i) {
                writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                writes[i].dstSet = set;
                writes[i].dstBinding = i;
                writes[i].descriptorCount = 1;
                writes[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                if (i < 2) writes[i].pImageInfo = &images[i];
                else writes[i].pBufferInfo = &regions_info;
            }
            vkUpdateDescriptorSets(device, 3, writes, 0, nullptr);
            sources.push_back({&u, set, at, static_cast<u32>(regions.size())});
            // The sample grids (xenos_edram_copy.vert): the source's scale, then the destination's.
            const i32 usx = u.msaa == 2 ? 2 : 1, usy = u.msaa ? 2 : 1, dsx = t.msaa == 2 ? 2 : 1, dsy = t.msaa ? 2 : 1;
            const bool other_mode = reinterpreted.count(from) != 0;
            for (const VkImageCopy &r : regions) {
                i32 *w = words + 8 * at++;
                w[0] = r.dstOffset.x;
                w[1] = r.dstOffset.y;
                w[2] = static_cast<i32>(r.extent.width);
                w[3] = static_cast<i32>(r.extent.height);
                // In sample space: the same mode's pixel offset times its grid.
                w[4] = other_mode ? r.srcOffset.x : (r.srcOffset.x - r.dstOffset.x) * dsx;
                w[5] = other_mode ? r.srcOffset.y : (r.srcOffset.y - r.dstOffset.y) * dsy;
                w[6] = usx | usy << 4 | dsx << 8 | dsy << 12;
                const auto code = recoded.find(from);
                // The depth's format: a depth source's (its bits into colour), or the destination's (a
                // colour source's bits into depth).
                // Above it, the colour side's kind of word (word_kind).
                w[7] = static_cast<i32>(u.depth ? u.depth_format | word_kind(t) << 4
                                                : t.depth ? t.depth_format | word_kind(u) << 4 : code != recoded.end() ? code->second : 0);
                bx0 = std::min(bx0, r.dstOffset.x);
                by0 = std::min(by0, r.dstOffset.y);
                bx1 = std::max(bx1, r.dstOffset.x + static_cast<i32>(r.extent.width));
                by1 = std::max(by1, r.dstOffset.y + static_cast<i32>(r.extent.height));
            }
        }
        const VkAccessFlags read_access = VK_ACCESS_SHADER_READ_BIT;
        const auto source_barrier = [&](const target &u, bool to_read) {
            const VkImageLayout u_kept = u.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            const VkAccessFlags u_access = u.depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                                                   : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            const VkPipelineStageFlags u_stage = u.depth ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                                                         : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            if (to_read) target_barrier(cb, u, u_kept, readable_of(u), u_access, read_access, u_stage, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
            else target_barrier(cb, u, readable_of(u), u_kept, read_access, u_access, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, u_stage);
        };
        for (const source_draw &d : sources) source_barrier(*d.u, true);
        const VkRect2D area{{bx0, by0}, {static_cast<u32>(bx1 - bx0), static_cast<u32>(by1 - by0)}};
        VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rbi.renderPass = t.depth ? pass_for(formats{}, t.msaa) : colour_pass(t.img.format, t.msaa);
        rbi.framebuffer = fb;
        rbi.renderArea = area;
        vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        {
            const target *one[1] = {&t};
            census_pass(0, extent, one, 1);
        }
        ++recording_makeup[2];
        const VkViewport viewport{0.0f, 0.0f, static_cast<float>(extent.width), static_cast<float>(extent.height), 0.0f, 1.0f};
        vkCmdSetViewport(cb, 0, 1, &viewport);
        vkCmdSetScissor(cb, 0, 1, &area);
        const float size[2] = {static_cast<float>(extent.width), static_cast<float>(extent.height)};
        vkCmdPushConstants(cb, copy_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof size, size);
        for (const source_draw &d : sources) {
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines[d.u->depth != t.depth][d.u->msaa != 0]);
            command_recording::forget_state(cb);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, copy_layout, 0, 1, &d.set, 0, nullptr);
            const auto bit_is = [&](i32 bit) { vkCmdPushConstants(cb, copy_layout, VK_SHADER_STAGE_FRAGMENT_BIT, sizeof size, sizeof bit, &bit); };
            if (t.depth && stencil_by_bits) bit_is(-1);
            vkCmdDraw(cb, 4, d.count, 0, d.first);
            if (t.depth && stencil_by_bits) {
                ++stencil_bit_copies;
                vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, copy_pipeline(true, t.msaa, t.img.format, d.u->msaa != 0, d.u->depth != t.depth, true));
                command_recording::forget_state(cb);
                for (i32 bit = 0; bit < 8; ++bit) {
                    vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 1u << bit);
                    bit_is(bit);
                    vkCmdDraw(cb, 4, d.count, 0, d.first);
                }
            }
        }
        vkCmdEndRenderPass(cb);
        for (const source_draw &d : sources) source_barrier(*d.u, false);
        return true;
    };
    // Copies from another MSAA mode can only be drawn: dropped (reported) where they cannot be.
    const bool can_draw = recording_pool && (t.depth || (t.img.format != VK_FORMAT_R32_SFLOAT && t.img.format != VK_FORMAT_R32G32_SFLOAT)) &&
                          (vk->sample_rate_shading || (!t.msaa && reinterpreted.empty()));
    if ((!reinterpreted.empty() || !recoded.empty() || (!blits && total >= 8)) && can_draw && draw_copies()) {
        phase(PHASE_OTHER);
        return;
    }
    // The other encoding's tiles are another host format: they can only be drawn.
    for (const auto &[from, code] : recoded) {
        report_unmodelled("xenos renderer", "EDRAM tiles a colour target of another kind of word wrote last: not carried over "
                                            "(it can only be drawn here, and that could not be done)", code);
        copies.erase(from);
    }
    if (copies.empty()) {
        phase(PHASE_OTHER);
        return;
    }
    for (const u64 from : reinterpreted) {
        report_unmodelled("xenos renderer", "EDRAM tiles a target of another MSAA mode wrote last: not carried over (it can only be drawn here, and that could not be done)");
        copies.erase(from);
    }
    target_barrier(cb, t, kept, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kept_access, VK_ACCESS_TRANSFER_WRITE_BIT, kept_stage,
            VK_PIPELINE_STAGE_TRANSFER_BIT);
    for (auto &[from, regions] : copies) {
        const target &u = targets.find(from)->second;
        target_barrier(cb, u, kept, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, kept_access, VK_ACCESS_TRANSFER_READ_BIT, kept_stage,
                VK_PIPELINE_STAGE_TRANSFER_BIT);
        vkCmdCopyImage(cb, u.img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       static_cast<u32>(regions.size()), regions.data());
        target_barrier(cb, u, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, kept, VK_ACCESS_TRANSFER_READ_BIT, kept_access,
                VK_PIPELINE_STAGE_TRANSFER_BIT, kept_stage);
    }
    target_barrier(cb, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kept, VK_ACCESS_TRANSFER_WRITE_BIT, kept_access,
            VK_PIPELINE_STAGE_TRANSFER_BIT, kept_stage);
    phase(PHASE_OTHER);
}

VkFramebuffer xenos_renderer::framebuffer_for(const colors &color, const target &depth, VkExtent2D &extent, std::string &error) {
    extent = {depth.width, depth.height};
    std::array<VkImage, 5> key{};
    std::array<VkImageView, 5> views{};
    u32 count = 0, msaa = depth.msaa;
    for (u32 i = 0; i < 4; ++i) {
        if (!color[i]) continue;
        extent = {std::min(extent.width, color[i]->width), std::min(extent.height, color[i]->height)};
        key[i] = color[i]->img.handle;
        views[count++] = color[i]->img.view;
        msaa = color[i]->msaa;
    }
    key[4] = depth.img.handle;
    views[count++] = depth.img.view;
    if (const auto found = framebuffers.find(key); found != framebuffers.end()) return found->second;
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = pass_for(formats_of(color), msaa);
    if (!fi.renderPass) {
        error = "xenos renderer: a render pass could not be made";
        return VK_NULL_HANDLE;
    }
    fi.attachmentCount = count;
    fi.pAttachments = views.data();
    fi.width = extent.width;
    fi.height = extent.height;
    fi.layers = 1;
    VkFramebuffer f{};
    if (vkCreateFramebuffer(device, &fi, nullptr, &f) != VK_SUCCESS) {
        error = "xenos renderer: a render target's framebuffer could not be made";
        return VK_NULL_HANDLE;
    }
    return framebuffers[key] = f;
}

std::array<u16, 32> xenos_renderer::slot_codes(const X::shader &s, const fetch_codes &fetches, u32 depth_export) {
    std::array<u16, 32> slots{};
    if (s.pixel && !(depth_export & ((NAMED & ~general_keeps) | SLOTS_ANY)) && !fetches[0]) { // a general variant's
        slots.fill(xenos_shader_generator::FETCH_COMMON);
        return slots;
    }
    u32 n = 0;
    for (u32 m = s.pixel ? s.fetch_slots : 0; m && n < fetches.size(); m &= m - 1, ++n) slots[static_cast<u32>(std::countr_zero(m))] = fetches[n];
    return slots;
}

std::span<const u32> xenos_renderer::with_textures(std::span<const u32> code) {
    // The array's length as a plain constant. AMD's Windows driver (31.0.21925.1001, a Vega 6) takes 25 to 35 ms more for every
    // pipeline of a module that holds an OpSpecConstant, also one whose shaders it has compiled before: 40 ms for 4, and
    // Rise of the Tomb Raider's first start 28 s of pauses for 20. The array of 32 itself costs it nothing. No shader of
    // this renderer's should keep a specialization constant.
    std::vector<u32> &fit = fitted.emplace_back(code.begin(), code.begin() + 5);
    fit.reserve(code.size());
    u32 length = 0;
    for (size_t at = 5; at < code.size() && code[at] >> 16; at += code[at] >> 16) {
        const u32 *w = &code[at];
        if (w[0] == (4u << 16 | 71) && w[2] == 1 && w[3] == 0) { // OpDecorate SpecId 0: XENOS_TEXTURES
            length = w[1];
            continue;
        }
        fit.insert(fit.end(), w, w + (w[0] >> 16));
        if (length && w[0] == (4u << 16 | 50) && w[2] == length) { // OpSpecConstant: an OpConstant
            fit[fit.size() - 4] = 4u << 16 | 43;
            fit.back() = texture_bindings;
        }
    }
    return fit;
}

void xenos_renderer::early_tests(std::vector<u32> &code) {
    // OpExecutionMode <the fragment entry point> EarlyFragmentTests, after the entry point's own modes.
    u32 entry = 0;
    size_t at = 0;
    for (size_t i = 5; i < code.size() && (code[i] >> 16);) {
        const u32 op = code[i] & 0xffff, words = code[i] >> 16;
        if (op == 15 && words >= 3 && code[i + 1] == 4) entry = code[i + 2], at = i + words; // OpEntryPoint Fragment
        else if (op == 16 && entry && words >= 3 && code[i + 1] == entry) at = i + words;  // OpExecutionMode
        else if (op != 15 && op != 16 && entry) break;
        i += words;
    }
    if (entry) code.insert(code.begin() + static_cast<std::ptrdiff_t>(at), {(3u << 16) | 16u, entry, 9u});
}

VkShaderModule xenos_renderer::shader_module(const X::shader &s, u32 interpolators, u32 param_gen, u32 depth_export, const fetch_codes &fetches, u64 guards,
                                             std::string &error) {
    const u64 key = module_key(s.hash, interpolators, param_gen, depth_export, fetches, guards);
    if (const auto found = modules.find(key); found != modules.end()) return found->second;
    const auto &generator = !s.pixel ? (depth_export & VERTEX_RECTANGLES ? *rectangle_generator : *vertex_generator) : depth_export & ROUNDS_DEPTH ? *rounded_pixel_generator : s.program.exports_depth && (depth_export & 1) ? *depth_pixel_generator : *pixel_generator;
    std::vector<u32> code = generator.module(s.program, interpolators, param_gen, !(depth_export & 2), s.hash, slot_codes(s, fetches, depth_export).data(), constant_sizes(depth_export),
                                             depth_export & GUARDS_KNOWN ? &guards : nullptr, nullptr, s.pixel && (depth_export & INPUTS_KEPT));
    if (s.pixel && (depth_export & EARLY_TESTS) && !code.empty()) early_tests(code);
    // XBOX360_SPIRV_DUMP=folder[,hash] (a debugging aid): each translated shader (or the one of that hash) written as
    // folder/<hash>.spv, to read with spirv-dis or spirv-cross.
    if (static const char *dump = test_env("XBOX360_SPIRV_DUMP"); dump && !code.empty()) {
        const char *comma = std::strchr(dump, ',');
        const std::string folder(dump, comma ? static_cast<size_t>(comma - dump) : std::strlen(dump));
        if (!comma || std::strtoull(comma + 1, nullptr, 16) == s.hash) {
            char path[512];
            std::snprintf(path, sizeof path, "%s/%016llx.spv", folder.c_str(), static_cast<unsigned long long>(s.hash));
            if (FILE *f = std::fopen(path, "wb")) {
                std::fwrite(code.data(), 4, code.size(), f);
                std::fclose(f);
            }
        }
    }
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = code.size() * 4;
    mi.pCode = code.data();
    VkShaderModule m{};
    if (vkCreateShaderModule(device, &mi, nullptr, &m) != VK_SUCCESS) {
        error = "xenos renderer: a translated shader's module could not be made";
        return VK_NULL_HANDLE;
    }
    return modules[key] = m;
}

// XBOX360_DEBUG_NO_ZCLIP=1 (a debugging aid): every draw's depth clamped rather than clipped, as with
// PA_CL_CLIP_CNTL's CLIP_DISABLE.
static bool debug_no_zclip() {
    static const bool on = test_env("XBOX360_DEBUG_NO_ZCLIP") != nullptr;
    return on;
}

u64 xenos_renderer::recipe::key() const {
    static_assert(sizeof(recipe) == 136 && std::is_trivially_copyable_v<recipe>);
    u32 words[sizeof(recipe) / 4];
    std::memcpy(words, this, sizeof words);
    u64 h = 0xcbf29ce484222325ull;
    for (const u32 w : words) h = mix(h, w);
    return h;
}

xenos_renderer::recipe xenos_renderer::recipe_of(const X::render_command &c, u32 interpolators, u32 param_gen,
                                                 const formats *in_pass, bool rounds) const {
    recipe r;
    r.vs = c.vs->hash;
    r.ps = c.ps->hash;
    r.interpolators = interpolators;
    r.param_gen = param_gen;
    r.prim = c.initiator & 0x3f;
    // A rectangle list (VGT_DI_PRIM_TYPE 8), the chip's screen-space rectangle: not clipped against the
    // near and far planes, its depth clamped (the host's depth clamp, as with CLIP_DISABLE). Rise of the
    // Tomb Raider builds its colour-grading LUT with rectangles whose z/w comes out -9 (a full-screen
    // quad at z 0.5 through its camera's projection): clipped here, the LUT left as stale EDRAM and its
    // menus washed out; drawn, the LUT a smooth grading table.
    constexpr u32 RECTANGLE_LIST_PRIM = 8;
    // PA_SU_SC_MODE_CNTL's culling and winding (bits 0-2); bit 3 alpha to mask (RB_COLORCONTROL bit 4:
    // the multisample state's alpha to coverage; packs made before had it 0, their meaning kept); bit 4
    // clipping off (PA_CL_CLIP_CNTL CLIP_DISABLE, bit 16): the host's depth clamp, where it has one
    // (make_pipeline; packs made before had it 0: those draws' pipelines are made again).
    r.mode = (c.reg(CTX::PA_SU_SC_MODE_CNTL) & 7) | ((c.reg(CTX::RB_COLORCONTROL) & 0x10) ? 8u : 0u) |
             (((c.reg(CTX::PA_CL_CLIP_CNTL) >> 16 & 1) || r.prim == RECTANGLE_LIST_PRIM || debug_no_zclip()) && vk->depth_clamp ? 0x10u : 0u);
    r.depth = c.reg(CTX::RB_DEPTHCONTROL);
    r.msaa = (c.reg(CTX::RB_SURFACE_INFO) >> 16) & 3;
    r.mask = c.reg(CTX::RB_COLOR_MASK) & 0xffff;
    // Each colour target the draw uses: its format and blending.
    for (u32 i = 0; i < 4; ++i)
        if ((c.color_targets() >> i) & 1) {
            r.color[i] = color_format((c.reg(CTX::color_info(i)) >> 16) & 0xf);
            r.blend[i] = c.reg(CTX::blend_control(i));
        }
    // XBOX360_PS_PROBE (a debugging aid, xenos_shader_spirv.cpp): the probed pixel shader's draws unblended, so a
    // target dump shows the register itself, not it blended over what was there.
    static const u64 probed = test_env("XBOX360_PS_PROBE") ? std::strtoull(test_env("XBOX360_PS_PROBE"), nullptr, 16) : 0;
    if (probed && c.ps && c.ps->hash == probed)
        for (u32 i = 0; i < 4; ++i)
            if ((c.color_targets() >> i) & 1) r.blend[i] = 0x00010001;
    // In a pass of other targets: the pass's attachments where the draw writes no colour (or uses no
    // target), untouched.
    if (in_pass)
        for (u32 i = 0; i < 4; ++i)
            if (!((c.color_targets() >> i) & 1) || !((r.mask >> (4 * i)) & 0xf)) {
                r.color[i] = (*in_pass)[i];
                r.blend[i] = 0x00010001;
                r.mask &= ~(0xfu << (4 * i));
            }
    // Primitive restart: indices from memory, PA_SU_SC_MODE_CNTL's multi_prim_ib_ena (bit 21), a
    // strip or fan (Vulkan restarts no lists).
    r.restart = (c.indices >= 0 || c.index_key) && ((c.reg(CTX::PA_SU_SC_MODE_CNTL) >> 21) & 1) && (r.prim == 3 || r.prim == 5 || r.prim == 6);
    // The inspector's wireframe: triangles over more than six vertices as their edges (a screen's
    // quad or triangle, post-processing's, stays whole).
    r.wire = wireframe && (r.prim == 4 || r.prim == 5 || r.prim == 6 || r.prim == 13) && (c.initiator >> 16) > 6;
    // The pixel shader's depth export, where SQ_PROGRAM_CNTL's PS_EXPORT_MODE (bits 27-30, Xenia's
    // name) turns it on: one shader can be drawn both ways. BioShock Infinite builds its half-size
    // depth for occlusion queries with a shader that exports the scene's depth (mode 3) and draws
    // its query boxes with the same shader, mode 0: with its export on there, each box took the
    // depth under it, failed the test and its query counted none. Bit 0 taken as the switch
    // (inferred: its modes 2, 4 and 6 come with shaders that export no depth, 3 with one that does).
    const u32 export_mode = (c.reg(CTX::SQ_PROGRAM_CNTL) >> 27) & 0xf;
    r.depth_export = c.ps->program.exports_depth && (export_mode & 1) ? 1u : 0u;
    // A depth-only draw (RB_MODECONTROL 5) whose pixel shader writes no depth: its kills do not
    // discard (Xenia's notes: no pixel shader runs in that mode unless it writes depth). Mass
    // Effect's occlusion query boxes are drawn so, their pixel shader ending in Direct3D's alpha
    // test (alpha 0 against 0.5): run for its kills, every box counted none and what it stood for
    // went undrawn (the Normandy's cockpit, its crew).
    if ((c.reg(CTX::RB_MODECONTROL) & 7) == 5 && !r.depth_export) r.depth_export = 2;
    // The tests before the shader (EARLY_TESTS) where the draw drops no pixel after them: early_possible, and the alpha
    // test off (RB_COLORCONTROL bit 3).
    if (rounds) r.depth_export |= ROUNDS_DEPTH;
    if (tests_early && early_possible(r.depth_export, r.mode, c.ps->kills) && !(c.reg(CTX::RB_COLORCONTROL) & 8)) r.depth_export |= EARLY_TESTS;
    // The conversion each slot the pixel shader samples needs, for its module's fetches (xenos_fetch_result's `known`).
    // XBOX360_FETCH_CODES=0 (a test switch): none named, each fetch takes the draw's.
    static const bool named = !(test_env("XBOX360_FETCH_CODES") && test_env("XBOX360_FETCH_CODES")[0] == '0');
    u32 sampled = 0;
    for (u32 m = c.ps->fetch_slots; m; m &= m - 1, ++sampled) {
        const u32 *f = &c.fetch[6 * static_cast<u32>(std::countr_zero(m))];
        const u32 code = fetch_code(f);
        if (!fetch_common(code, f)) r.depth_export |= SLOTS_ANY;
        if (named && sampled < r.fetches.size()) r.fetches[sampled] = static_cast<u16>(0x8000u | code | fetch_bound(f));
    }
    // Whether the constants the pixel shader reads are all of an ordinary size (xenos_shader_generator::module). Not known of
    // those an export of the GPU's has still to write.
    if (named && c.rare().constant_reads.empty()) {
        u32 largest = 0;
        if (c.taken_ps != c.ps.get()) largest = ~0u; // (its words are another's)
        else
            for (const u16 i : c.ps->constant_words) largest = std::max(largest, c.alu[c.alu_vs + i] & 0x7fffffffu);
        r.depth_export |= largest < (127u + xenos_shader_generator::CONSTANT_BOUND) << 23 ? CONSTANTS_BOUNDED : CONSTANTS_ANY;
    } else if (named) {
        r.depth_export |= CONSTANTS_ANY;
    }
    // What the draw's boolean constants turn off, left out of its shaders. The chip jumps over it: every material of a game's one
    // large shader had run the parts of all the others and dropped them. XBOX360_GUARDS=0 (a test switch): so still.
    static const bool by_guards = !(test_env("XBOX360_GUARDS") && test_env("XBOX360_GUARDS")[0] == '0');
    if (by_guards && !(c.vs->program.guards.empty() && c.ps->program.guards.empty()))
        r.depth_export |= GUARDS_KNOWN, r.vs_guards = c.vs_met, r.ps_guards = c.ps_met;
    if (c.ps->program.exports_depth && !(export_mode & 1))
        report_unmodelled("xenos renderer", "a pixel shader's depth export off (SQ_PROGRAM_CNTL PS_EXPORT_MODE bit 0 clear): the rasterised depth, by mode", export_mode);
    if ((export_mode & 1) && !c.ps->program.exports_depth)
        report_unmodelled("xenos renderer", "SQ_PROGRAM_CNTL PS_EXPORT_MODE bit 0 with a pixel shader that exports no depth: ignored, by mode", export_mode);
    if (export_mode & ~1u)
        report_unmodelled("xenos renderer", "SQ_PROGRAM_CNTL PS_EXPORT_MODE bits 1-3: not modelled, by mode", export_mode);
    // (3 and 4, tests: every program's, and those of half the recipes, so that a depth pre-pass and the pass after it differ in it.)
    const int mode = general_mode();
    return (mode == 2 && has_general(*c.ps)) || mode == 3 || (mode == 4 && r.key() & 1) ? general_of(r) : r;
}

int xenos_renderer::general_mode() {
    static const int mode = [] {
        const char *e = test_env("XBOX360_GENERAL");
        return e ? std::atoi(e) : 1;
    }();
    return mode;
}

void xenos_renderer::draw_inputs(const X::render_command &c, u32 &interpolators, u32 &param_gen) {
    interpolators = std::min(16u, ((c.reg(CTX::SQ_PROGRAM_CNTL) >> 8) & 0x3f) + 1);
    // The generated parameters' register (SQ_CONTEXT_MISC bits 8-15) where SQ_PROGRAM_CNTL asks for them.
    param_gen = ((c.reg(CTX::SQ_PROGRAM_CNTL) >> 18) & 1) ? (c.reg(CTX::SQ_CONTEXT_MISC) >> 8) & 0xff : xenos_shader_generator::NO_PARAM_GEN;
}

void xenos_renderer::words_cleared(target &t, i32 x0, i32 y0, i32 x1, i32 y1) {
    const i32 tw = static_cast<i32>(tile_width(t.msaa, false)), th = static_cast<i32>(tile_height(t.msaa)), per_row = (static_cast<i32>(t.pitch) + tw - 1) / tw;
    const i32 w = static_cast<i32>(t.width), h = static_cast<i32>(t.height);
    for (i32 ty = std::max(0, (y0 + th - 1) / th); ty * th < h && std::min(ty * th + th, h) <= y1; ++ty)
        for (i32 tx = std::max(0, (x0 + tw - 1) / tw); tx < per_row && tx * tw < w && std::min(tx * tw + tw, w) <= x1; ++tx)
            t.word_tile((t.base + static_cast<u32>(ty * per_row + tx)) % EDRAM_TILES, false);
}

bool xenos_renderer::depth_rounds(const X::render_command &c, const target *zt) const {
    if (!zt || !zt->words()) return false;
    const u32 dc = c.reg(CTX::RB_DEPTHCONTROL), test = (dc >> 4) & 7;
    const bool equal = test == 2 || test == 5;
    if (!(dc & 2) || !(equal || ((dc & 4) && zt->words_equal(batch_number))) || c.flat) return false;
    if (zt->samples == VK_SAMPLE_COUNT_1_BIT) return !equal || zt->unrounded_at <= zt->words_at || ((dc & 4) && zt->words_equal(batch_number));
    report_unmodelled("xenos renderer", "a draw testing for equal depth, or writing depth, among depths that came back from EDRAM's words in a multisampled "
                                        "target: its own not rounded as those are (it would take a run of the pixel shader for each sample)", zt->msaa);
    return false;
}

VkPipeline xenos_renderer::pipeline_there(const X::render_command &c) const {
    if (!c.vs || !c.ps) return VK_NULL_HANDLE;
    u32 interpolators, param_gen;
    draw_inputs(c, interpolators, param_gen);
    const recipe r = recipe_of(c, interpolators, param_gen, nullptr);
    if (r.wire) return VK_NULL_HANDLE;
    const auto found = pipelines.find(r.key());
    return found != pipelines.end() ? found->second : VK_NULL_HANDLE;
}

VkPipeline xenos_renderer::pipeline_waited(const X::render_command &c, u32 interpolators, u32 param_gen, const formats *in_pass, u32 &wait_ms, bool rounds) {
    const recipe r = recipe_of(c, interpolators, param_gen, in_pass, rounds);
    const u64 key = r.key();
    const auto from = std::chrono::steady_clock::now();
    bool not_ready = false;
    const VkPipeline p = pack_take(key, true, not_ready, false, wait_ms, true);
    const u64 ns = ns_since(from);
    wait_ms -= std::min(wait_ms, static_cast<u32>(ns / 1'000'000));
    ++job_now.waited, job_now.waited_ns += ns;
    if (stall_lines < 2000) {
        ++stall_lines;
        char stamp[16];
        wall_stamp(stamp);
        std::fprintf(stderr, "[xenos] %s a draw waited %.1f ms for its pipeline %016llx, not to be left out%s\n", stamp, ns / 1e6,
                     static_cast<unsigned long long>(key), p ? "" : ": not built in the time its batch has for that");
    }
    if (!p) return VK_NULL_HANDLE;
    ++draws_waited_for;
    draws_waited_ns += ns;
    pack_note(r, *c.vs, *c.ps);
    return pipelines[key] = p;
}

VkPipeline xenos_renderer::pipeline(const X::render_command &c, u32 interpolators, u32 param_gen, std::string &error,
                                    const formats *in_pass, bool rounds) {
    const recipe r = recipe_of(c, interpolators, param_gen, in_pass, rounds);
    const u64 key = r.key();
    pipeline_not_ready = false;
    open_given = mixed_given = whole_given = false;
    if (const auto found = pipelines.find(key); found != pipelines.end()) return found->second;
    // Built ahead by the shader pack's threads (from an earlier run's pack, or this batch's lookahead,
    // whose recipe the pack keeps now).
    const bool async = pipeline_async && async_pipelines && pack && !r.wire;
    bool not_ready = false;
    // Where pipelines are built whole: a slower one draws for this one (found below), its own looked for when the threads have
    // built some. Each such draw went through the pack's lock and its queues: 2.1 million in a first start of Rise of the Tomb Raider.
    if (!fast_linking && async)
        if (const auto at = linked.find(key); at != linked.end()) {
            if (at->second.seen != batch_builds) {
                if (const VkPipeline p = pack_built(key)) {
                    linked.erase(at);
                    return pipelines[key] = p;
                }
                if (at->second.early)
                    if (const VkPipeline p = pack_built(at->second.early)) at->second.p = pipelines[at->second.early] = p, at->second.early = 0;
                at->second.seen = batch_builds;
            }
            general_draws += at->second.open, stageless_draws += at->second.stageless;
            if (at->second.states) open_given = whole_given = true, open_state = r;
            open_drawn(at->second, key, c);
            return at->second.p;
        }
    if (fast_linking && async) {
        const auto at = linked.find(key);
        if (fast_linking == 1 && (at == linked.end() || at->second.seen != batch_builds)) {
            if (const VkPipeline p = pack_built(key)) {
                pack_note(r, *c.vs, *c.ps);
                return pipelines[key] = p;
            }
            if (at != linked.end()) at->second.seen = batch_builds;
        }
        if (at != linked.end()) {
            ++link_draws;
            if (at->second.open) ++open_draws, stageless_draws += at->second.stageless, open_given = true, open_state = r, open_drawn(at->second, key, c);
            return at->second.p;
        }
        program_asked(*c.vs), program_asked(*c.ps);
        pack_ahead(c, in_pass, rounds); // the whole one queued where the pack does not know it, its halves in front of everything
        pack_note(r, *c.vs, *c.ps);
        if (open_states) {
            // Its program's open one until its own whole one is built.
            const recipe open = open_of(r);
            if (const VkPipeline p = linked_pipeline(open, open.key(), true)) {
                ++link_draws, ++open_draws, stageless_draws += !open.ps;
                open_given = true, open_state = r;
                linked[key] = {p, batch_builds, true, !open.ps};
                return p;
            }
            // Its pixel half alone is there: the interpreter runs its vertices until the other is.
            if (open_mixed) {
                const recipe mixed = mixed_of(open);
                u32 first, count, weight;
                if (const VkPipeline p = linked_pipeline(mixed, mixed.key(), true); p && interp_program(*c.vs, first, count, weight)) {
                    ++link_draws, ++open_draws, ++mixed_draws, stageless_draws += !open.ps;
                    open_given = mixed_given = true, open_state = r;
                    return p;
                }
            }
            ++links_without;
            pipeline_not_ready = true;
            return VK_NULL_HANDLE;
        }
        const bool longer = has_general(*c.ps);
        const recipe any = longer || stands_in() ? general_of(r) : recipe{};
        if (!longer && stands_in()) stand_in_met(r, key, any);
        if (const VkPipeline p = linked_pipeline(r, key, true)) {
            ++link_draws;
            return p;
        }
        // Its general variant (general_mode; stands_in), linked of its halves where they are there; a long program's asked for
        // behind this draw's own.
        if (longer || stands_in()) {
            const u64 any_key = any.key();
            const auto there = linked.find(any_key);
            if (const VkPipeline p = any_key == key ? VK_NULL_HANDLE : there != linked.end() ? there->second.p : linked_pipeline(any, any_key, false)) {
                ++link_draws, ++(longer ? general_draws : stand_in_draws);
                return p;
            }
            if (longer && any_key != key) general_halves(any, *c.vs, *c.ps);
        }
        // The one without early tests draws the same pixels: whole, where it is at hand.
        if (r.depth_export & EARLY_TESTS) {
            recipe plain = r;
            plain.depth_export &= ~EARLY_TESTS;
            const u64 plain_key = plain.key();
            if (const auto found = pipelines.find(plain_key); found != pipelines.end()) return found->second;
            if (const VkPipeline p = pack_built(plain_key)) return pipelines[plain_key] = p;
        }
        ++links_without;
        pipeline_not_ready = true;
        return VK_NULL_HANDLE;
    }
    if (!r.wire) program_asked(*c.vs), program_asked(*c.ps);
    // Its tests early: the pipeline without them draws the same pixels (the tests after the shader). Where that one is at
    // hand (a pack of before the early tests holds it) it draws until its own is built, with no moment's wait for that.
    VkPipeline plain_pipeline = VK_NULL_HANDLE;
    u64 plain_key = 0;
    if (r.depth_export & EARLY_TESTS) {
        recipe plain = r;
        plain.depth_export &= ~EARLY_TESTS;
        plain_key = plain.key();
        if (const auto found = pipelines.find(plain_key); found != pipelines.end()) plain_pipeline = found->second;
    }
    // A long program's general variant: the same pixels too, whatever this draw's guards, conversions and constants.
    const bool with_general = async && general_for(r, c);
    if (async && (with_general || (open_layouts && !open_states))) note_form(*c.vs); // (general_at's, stageless_for's)
    // (One with no pixel stage: its own with its vertex program's form stands in, as a general variant does.)
    const bool stageless = async && !with_general && stageless_for(r, c);
    const bool general = with_general || stageless;
    const recipe any = stageless ? stageless_at(r) : general ? general_at(r) : recipe{};
    const u64 any_key = general ? any.key() : 0;
    const bool any_open = with_general && general_open; // (it takes this draw's state: set_state)
    bool plain_open = false;
    if (general && !plain_pipeline && any_key != key)
        if (const auto found = pipelines.find(any_key); found != pipelines.end()) plain_pipeline = found->second, plain_open = any_open;
    // (Its general variant without the early tests, built for a draw with the alpha test on: the same pixels, until the early one is.)
    bool late_general = false;
    if (with_general && !plain_pipeline && any_key != key && (any.depth_export & general_keeps)) {
        recipe late = any;
        late.depth_export &= ~EARLY_TESTS;
        if (const auto found = pipelines.find(late.key()); found != pipelines.end()) plain_pipeline = found->second, plain_open = any_open, late_general = true;
    }
    // One a compile thread is building is waited for a moment only where the draw would be left out. With the interpreter
    // it is drawn meanwhile: a pipeline takes tens to hundreds of ms to build, so the moment ended without it for nearly
    // every draw, and each draw of a state being built waited one (2 ms asked last 13-16 ms on Windows: five draws of
    // such states a batch held Far Cry 3's first scene at ten pictures a second while its pipelines were built).
    if (const VkPipeline p = pack_take(key, async, not_ready, false, plain_pipeline || interp_mode ? 0 : 2)) {
        if (!r.wire) pack_note(r, *c.vs, *c.ps);
        return pipelines[key] = p;
    }
    if (async && !not_ready) {
        // Unknown to the pack: queued for its threads (the batch's lookahead queues most first).
        pack_ahead(c, in_pass, rounds);
        bool queued = false;
        if (const VkPipeline p = pack_take(key, true, queued)) { // built in the meantime
            pack_note(r, *c.vs, *c.ps);
            return pipelines[key] = p;
        }
        not_ready = queued;
    }
    if (not_ready) {
        // The pack keeps its recipe from now, not from the draw that takes the pipeline: a state drawn for less time than
        // its pipeline takes to build was never taken, and met again unbuilt at every start.
        if (!r.wire) pack_note(r, *c.vs, *c.ps);
        if (plain_pipeline) {
            general_draws += general;
            // (The late one: the early one is asked for, and takes its place when the threads have built some.)
            u64 early_key = 0;
            if (late_general) {
                if (const VkPipeline early = pack_general(any, *c.vs, *c.ps)) plain_pipeline = pipelines[any_key] = early;
                else early_key = any_key;
            }
            linked[key] = {plain_pipeline, batch_builds, general, stageless};
            linked[key].early = early_key;
            if (plain_open) linked[key].states = true, open_given = whole_given = true, open_state = r;
            return plain_pipeline;
        }
        if (r.depth_export & EARLY_TESTS) {
            bool plain_not_ready = false;
            if (const VkPipeline p = pack_take(plain_key, true, plain_not_ready)) return pipelines[plain_key] = p;
        }
        if (general && any_key != key) {
            const u64 likely = interp_mode && !fast_linking ? interp_estimate(c, !pixels_idle(r, c)) : 0;
            // (Built among the spare jobs meanwhile, or asked for in front by pack_ahead: not asked for here.)
            if (const VkPipeline p = general_always ? pack_general(any, *c.vs, *c.ps, false, likely) : pack_built(any_key)) {
                ++general_draws;
                linked[key] = {p, batch_builds, true, stageless};
                if (any_open) linked[key].states = true, open_given = whole_given = true, open_state = r;
                return pipelines[any_key] = p;
            }
            // Its vertex program still to compile: the interpreter's vertex stage beside its pixel program until then (general_mixed).
            if (general_mixed && any_open && !pack_vertex_compiled(any)) {
                const recipe mixed = mixed_of(any);
                const u64 mixed_key = mixed.key();
                VkPipeline p = VK_NULL_HANDLE;
                if (const auto found = pipelines.find(mixed_key); found != pipelines.end()) p = found->second;
                else if ((p = pack_general(mixed, *c.vs, *c.ps, false, likely))) pipelines[mixed_key] = p;
                u32 first, count, weight;
                if (p && interp_program(*c.vs, first, count, weight)) {
                    ++general_draws, ++mixed_draws;
                    open_given = mixed_given = whole_given = true, open_state = r;
                    return p;
                }
            }
        }
        pipeline_not_ready = true;
        return VK_NULL_HANDLE;
    }
    // Built here, the draw waiting: a stall the pack spares the next run.
    const auto start = std::chrono::steady_clock::now();
    const VkShaderModule vs = shader_module(*c.vs, 0, xenos_shader_generator::NO_PARAM_GEN, (r.prim == 8 ? VERTEX_RECTANGLES : 0) | (r.depth_export & GUARDS_KNOWN), {}, r.vs_guards, error),
                         ps = vs ? shader_module(*c.ps, interpolators, param_gen, r.depth_export, r.fetches, r.ps_guards, error) : VK_NULL_HANDLE;
    if (!ps) return VK_NULL_HANDLE;
    formats color{};
    for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(r.color[i]);
    const VkRenderPass pass = pass_for(color, r.msaa);
    if (!pass) {
        error = "xenos renderer: a render pass could not be made";
        return VK_NULL_HANDLE;
    }
    VkPipeline p{};
    if (fast_linking == 2 && !r.wire) {
        // XBOX360_FAST_LINK=only where the draws build their own (a replay): the same halves, made and linked here.
        const u32 unblended = unblended_of(r);
        VkPipeline halves[2] = {make_part(r, VERTEX_HALF, vs, pass, unblended, pipeline_cache),
                                make_part(r, PIXEL_HALF, draws_pixels(r, unblended) ? ps : VK_NULL_HANDLE, pass, unblended, pipeline_cache)};
        if (halves[0] && halves[1]) p = link_halves(r, pass, unblended, halves[0], halves[1]);
        // (A linked pipeline needs its halves for as long as it is drawn with.)
        own_halves.insert(own_halves.end(), std::begin(halves), std::end(halves));
    } else p = make_pipeline(r, vs, ps, pass, unblended_of(r), pipeline_cache);
    if (!p) {
        error = "xenos renderer: a draw's pipeline could not be made";
        return VK_NULL_HANDLE;
    }
    const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    ++draw_builds;
    draw_build_ns += ns;
    ++job_now.built, job_now.built_ns += ns;
    draw_build_max_ns = std::max(draw_build_max_ns, ns);
    // Each long one, stamped to set beside a hitch (the core's [xbox360 hitch] lines, a recording).
    if (ns >= 5'000'000 && stall_lines < 2000) {
        ++stall_lines;
        char stamp[16];
        wall_stamp(stamp);
        std::fprintf(stderr, "[xenos] %s a draw built its pipeline %016llx: %.1f ms (%s; vs %zu, ps %zu words)\n", stamp,
                     static_cast<unsigned long long>(key), ns / 1e6,
                     in_pass ? "for a pass of other targets" : !async ? "no background build asked" : "not queued for the pack's threads",
                     c.vs->words.size(), c.ps->words.size());
    }
    if (!r.wire) pack_note(r, *c.vs, *c.ps);
    return pipelines[key] = p;
}

// The interpreter's push constants: the vertex skeleton's (push_block), then each stage's program
// in the steps buffer and the pixel shader's inputs (xenos_interp.vert, .frag).
struct interp_push_block {
    push_block draw;
    u32 program[4]; // the vertex shader's first step and count, the pixel shader's
    u32 inputs[4];  // the interpolators the pixel shader starts with, param_gen's register, kills discard | the vertex shader's
                    // exports << 8, the pixel shader's first register (xenos_interpreter::shape)
};

bool xenos_renderer::interp_setup() {
    // XBOX360_INTERP_DYNAMIC=0: every state baked, a pipeline each.
    static const char *dynamic = test_env("XBOX360_INTERP_DYNAMIC");
    interp_dynamic = INTERP_BUILT_AHEAD && vk->dynamic_topology && !(dynamic && *dynamic == '0');
    // Its shaders ask a subgroup whether any of it still runs a step (vote). Where the device has no such question in both stages each
    // invocation asks itself: slower, the steps then its own, and as right.
    VkPhysicalDeviceSubgroupProperties groups{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &groups};
    vkGetPhysicalDeviceProperties2(vk->phys, &properties);
    constexpr VkShaderStageFlags BOTH = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    const bool vote = (groups.supportedOperations & VK_SUBGROUP_FEATURE_VOTE_BIT) && (groups.supportedStages & BOTH) == BOTH &&
                      !(test_env("XBOX360_INTERP_VOTE") && test_env("XBOX360_INTERP_VOTE")[0] == '0');
    interp_stamp = 0xcbf29ce484222325ull;
    std::vector<u32> alone;
    const auto module = [&](std::span<const u32> code, VkShaderModule &out) {
        code = with_textures(code);
        for (const u32 w : code) interp_stamp = (interp_stamp ^ w) * 0x100000001b3ull;
        if (!vote) {
            alone.assign(code.begin(), code.end());
            for (size_t at = 5; at < alone.size() && alone[at] >> 16; at += alone[at] >> 16) {
                u32 *w = &alone[at];
                if (w[0] == (2u << 16 | 17) && w[1] >= 61 && w[1] <= 68) w[1] = 1; // OpCapability GroupNonUniform*: Shader (once more)
                else if (w[0] == (5u << 16 | 335)) w[0] = 4u << 16 | 83, w[3] = w[4], w[4] = 1u << 16; // OpGroupNonUniformAny: OpCopyObject, OpNop
            }
            code = alone;
        }
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = code.size_bytes();
        mi.pCode = code.data();
        return vkCreateShaderModule(device, &mi, nullptr, &out) == VK_SUCCESS;
    };
    using namespace xenos_interpreter;
    if (!module(xenos_interp_vs_any_spv, interp_vs[ANY]) || !module(xenos_interp_vs_small_spv, interp_vs[SMALL]) ||
        !module(xenos_interp_vs_middle_spv, interp_vs[MIDDLE]) || !module(xenos_interp_vs_rectangles_spv, interp_vs_rectangles) ||
        !module(xenos_interp_fs_any_spv, interp_fs[ANY][0]) || !module(xenos_interp_fs_depth_any_spv, interp_fs[ANY][1]) ||
        !module(xenos_interp_fs_rounded_any_spv, interp_fs[ANY][2]) || !module(xenos_interp_fs_small_spv, interp_fs[SMALL][0]) ||
        !module(xenos_interp_fs_depth_small_spv, interp_fs[SMALL][1]) || !module(xenos_interp_fs_rounded_small_spv, interp_fs[SMALL][2]) ||
        !module(xenos_interp_fs_middle_spv, interp_fs[MIDDLE][0]) || !module(xenos_interp_fs_depth_middle_spv, interp_fs[MIDDLE][1]) ||
        !module(xenos_interp_fs_rounded_middle_spv, interp_fs[MIDDLE][2]))
        return false;
    // Set 2: the steps; sets 0 and 1 the draw's own (the same set layouts, so its sets bind here too).
    const VkDescriptorSetLayoutBinding steps{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 1;
    li.pBindings = &steps;
    if (vkCreateDescriptorSetLayout(device, &li, nullptr, &interp_set_layout) != VK_SUCCESS) return false;
    const VkDescriptorSetLayout sets[3] = {set_layout, texture_set_layout, interp_set_layout};
    const VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(interp_push_block)};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 3;
    pli.pSetLayouts = sets;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &range;
    if (vkCreatePipelineLayout(device, &pli, nullptr, &interp_layout) != VK_SUCCESS) return false;
    const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
    VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pci.maxSets = 1;
    pci.poolSizeCount = 1;
    pci.pPoolSizes = &size;
    if (vkCreateDescriptorPool(device, &pci, nullptr, &interp_pool) != VK_SUCCESS) return false;
    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool = interp_pool;
    dai.descriptorSetCount = 1;
    dai.pSetLayouts = &interp_set_layout;
    if (vkAllocateDescriptorSets(device, &dai, &interp_set) != VK_SUCCESS) return false;
    if (!make_buffer(INTERP_STEP_BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, interp_steps) || !interp_steps.mapped) return false;
    const VkDescriptorBufferInfo info{interp_steps.handle, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = interp_set;
    w.dstBinding = 0;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w.pBufferInfo = &info;
    vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
    interp_used = 0;
    return true;
}

void xenos_renderer::interp_teardown() {
    if (stencil_bit_copies) std::fprintf(stderr, "[xenos renderer] %llu copies into depth targets with their stencil bit by bit\n", static_cast<unsigned long long>(stencil_bit_copies));
    if (linked_waits)
        std::fprintf(stderr, "[xenos] %llu draws waited for the halves of their pipelines, past what the interpreter may draw of a batch: %.1f ms in all\n",
                     static_cast<unsigned long long>(linked_waits), linked_waits_ns / 1e6);
    if (linked_late)
        std::fprintf(stderr, "[xenos] %llu more were interpreted after all, their halves not there in the time the interpreter takes: %.1f ms waited in all\n",
                     static_cast<unsigned long long>(linked_late), linked_late_ns / 1e6);
    if (interp_mode && (interp_draws || interp_refused || interp_left_out))
        std::fprintf(stderr, "[xenos] the shader interpreter drew %llu draws (%llu pipelines built here, %.1f ms; %llu states pre-built from the "
                     "pack, %llu more from the seed, %zu in use; %llu draws left out while their state's was built; %llu shaders it could not run; %u steps; "
                     "%llu shaders encoded in %.2f ms, %.1f us each; %llu further parts submitted for its draws' cost, "
                     "%llu draws too costly for it)\n",
                     static_cast<unsigned long long>(interp_draws), static_cast<unsigned long long>(interp_builds), interp_build_ns / 1e6,
                     static_cast<unsigned long long>(interp_prebuilt), static_cast<unsigned long long>(interp_seeded), interp_pipelines.size(),
                     static_cast<unsigned long long>(interp_left_out),
                     static_cast<unsigned long long>(interp_refused), interp_used, static_cast<unsigned long long>(interp_encodes),
                     interp_encode_ns / 1e6, interp_encodes ? interp_encode_ns / 1e3 / static_cast<double>(interp_encodes) : 0.0,
                     static_cast<unsigned long long>(interp_parts), static_cast<unsigned long long>(interp_costly));
    if (interp_idle)
        std::fprintf(stderr, "[xenos] %llu of its draws ran none of their pixel steps (nothing of them shows)\n",
                     static_cast<unsigned long long>(interp_idle));
    for (auto &[key, p] : interp_pipelines)
        if (p) vkDestroyPipeline(device, p, nullptr);
    interp_pipelines.clear();
    interp_programs.clear();
    interp_used = 0;
    if (interp_steps.handle) free_buffer(interp_steps);
    interp_steps = {};
    if (interp_pool) vkDestroyDescriptorPool(device, std::exchange(interp_pool, VK_NULL_HANDLE), nullptr);
    interp_set = VK_NULL_HANDLE;
    if (interp_layout) vkDestroyPipelineLayout(device, std::exchange(interp_layout, VK_NULL_HANDLE), nullptr);
    if (interp_set_layout) vkDestroyDescriptorSetLayout(device, std::exchange(interp_set_layout, VK_NULL_HANDLE), nullptr);
    const auto drop = [&](VkShaderModule &m) { if (m) vkDestroyShaderModule(device, std::exchange(m, VK_NULL_HANDLE), nullptr); };
    std::ranges::for_each(interp_vs, drop), drop(interp_vs_rectangles);
    for (auto &kinds : interp_fs) std::ranges::for_each(kinds, drop);
}

bool xenos_renderer::interp_program(const X::shader &s, u32 &first, u32 &count, u32 &weight, const u32 *loops) {
    auto [found, added] = interp_programs.try_emplace(s.hash);
    interp_entry &e = found->second;
    if (added) {
        std::vector<u32> words;
        std::string why;
        const auto start = std::chrono::steady_clock::now();
        xenos_interpreter::shape shape;
        const bool encoded = xenos_interpreter::encode(s.program, words, shape, why);
        ++interp_encodes;
        interp_encode_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
        if (!encoded) {
            ++interp_refused;
            report_unmodelled("xenos renderer", ("the shader interpreter cannot run a shader: " + why).c_str());
        } else if ((interp_used + words.size() / xenos_interpreter::STEP_WORDS) * xenos_interpreter::STEP_WORDS * 4 > INTERP_STEP_BYTES) {
            ++interp_refused;
            report_unmodelled("xenos renderer", "the shader interpreter's steps buffer is full: further new shaders' draws left out while built");
        } else {
            // Appended: the steps already there may be in use by batches in flight.
            const u32 steps = static_cast<u32>(words.size() / xenos_interpreter::STEP_WORDS);
            // XBOX360_INTERP_STEPS=file (tests'): every program's steps appended there, a head of five words before each.
            static const char *to = test_env("XBOX360_INTERP_STEPS");
            if (to)
                if (FILE *f = std::fopen(to, "ab")) {
                    const u32 head[5] = {steps, static_cast<u32>(s.hash), shape.first + std::max(shape.registers, 1u) + (s.program.pixel ? 0u : 100u),
                                         s.program.pixel ? shape.first : shape.exports | 1u << 20, shape.fits == xenos_interpreter::ANY};
                    std::fwrite(head, 4, 5, f), std::fwrite(words.data(), 4, words.size(), f), std::fclose(f);
                }
            std::memcpy(static_cast<u32 *>(interp_steps.mapped) + static_cast<size_t>(interp_used) * xenos_interpreter::STEP_WORDS, words.data(),
                        words.size() * 4);
            vmaFlushAllocation(vk->allocator, interp_steps.allocation, static_cast<VkDeviceSize>(interp_used) * xenos_interpreter::STEP_WORDS * 4,
                               words.size() * 4);
            e = {interp_used, steps, xenos_interpreter::weight(s.program), true, std::ranges::any_of(s.program.steps, [](const auto &st) {
                     return st.what == X::UCODE::step::kind::loop_start && st.loop != X::UCODE::DO_WHILE;
                 }), shape};
            interp_used += steps;
        }
    }
    first = e.first;
    count = e.count;
    weight = loops && e.counted_loops ? xenos_interpreter::weight(s.program, loops) : e.weight;
    return e.ok;
}

std::array<u32, 2> xenos_renderer::interp_sizes(const X::render_command &c) {
    // XBOX360_INTERP_SIZES=0 (tests'): the size that runs every program alone.
    static const bool sizes = !(test_env("XBOX360_INTERP_SIZES") && test_env("XBOX360_INTERP_SIZES")[0] == '0');
    u32 first, count, weight;
    if (!sizes || !c.vs || !c.ps || !interp_program(*c.vs, first, count, weight) || !interp_program(*c.ps, first, count, weight)) return {};
    return {interp_programs[c.vs->hash].shape.fits, interp_programs[c.ps->hash].shape.fits};
}

bool xenos_renderer::pixels_idle(const recipe &r, const X::render_command &c) {
    u32 written = 0;
    for (u32 i = 0; i < 4; ++i)
        if (r.color[i]) written |= r.mask >> (4 * i) & 0xf;
    return !written && early_possible(r.depth_export, r.mode, c.ps->kills) && !(c.reg(CTX::RB_COLORCONTROL) & 8);
}

u64 xenos_renderer::interp_estimate(const X::render_command &c, bool pixels) {
    u32 first, count, vertex, pixel;
    if (!c.vs || !c.ps || !interp_program(*c.vs, first, count, vertex) || !interp_program(*c.ps, first, count, pixel)) return 0;
    const auto sizes = interp_sizes(c);
    const u32 tl = c.reg(CTX::PA_SC_WINDOW_SCISSOR_TL), br = c.reg(CTX::PA_SC_WINDOW_SCISSOR_BR), depth_control = c.reg(CTX::RB_DEPTHCONTROL);
    const u64 across = std::min<u64>((br & 0x7fff) > (tl & 0x7fff) ? (br & 0x7fff) - (tl & 0x7fff) : 0, c.reg(CTX::RB_SURFACE_INFO) & 0x3fff);
    const u64 down = ((br >> 16) & 0x7fff) > ((tl >> 16) & 0x7fff) ? ((br >> 16) & 0x7fff) - ((tl >> 16) & 0x7fff) : 0;
    const u32 vertices = c.initiator >> 16;
    const bool fills = (c.initiator & 0x3f) == 8 || vertices <= (!(depth_control & 2) ? INTERP_PASS_VERTICES : !(depth_control & 4) ? INTERP_VOLUME_VERTICES : INTERP_OBJECT_VERTICES);
    return ((pixels ? std::min<u64>(across * down, 2621440) * pixel * INTERP_SHARE[1][sizes[1]] / (fills ? 1 : 64) : 0) +
            u64{vertices} * vertex * INTERP_SHARE[0][sizes[0]]) / 32;
}

VkPipeline xenos_renderer::interp_pipeline(const X::render_command &c, bool &kills, std::string &error, const formats *in_pass,
                                           bool *not_ready, bool rounds) {
    u32 interpolators, param_gen;
    draw_inputs(c, interpolators, param_gen);
    const recipe whole = recipe_of(c, interpolators, param_gen, in_pass, rounds);
    // The shaders and their inputs are the push constants' and the steps': the state alone.
    kills = !(whole.depth_export & 2);
    interp_state = whole;
    if (not_ready) *not_ready = false;
    recipe r = interp_recipe(whole, interp_sizes(c));
    if (not_ready && pack && (r.interpolators || r.param_gen)) {
        // Of the draw's own sizes where the compile threads have it built, asked of them where not: the one that runs every program,
        // built ahead for nearly every state, draws until then.
        const u64 fitting = r.key();
        interp_state_sizes = {r.interpolators, r.param_gen};
        if (const auto found = interp_pipelines.find(fitting); found != interp_pipelines.end()) return found->second;
        bool waiting = false;
        if (const VkPipeline made = pack_take(fitting, true, waiting, true, 0)) return interp_pipelines[fitting] = made;
        if (!waiting) interp_queue(r, true);
        r = interp_recipe(whole);
    }
    interp_state_sizes = {r.interpolators, r.param_gen};
    const u64 key = r.key();
    if (const auto found = interp_pipelines.find(key); found != interp_pipelines.end()) return found->second;
    if (not_ready && pack) {
        // The compile threads': built (pre-built at the pack's opening, or a batch's lookahead), else
        // queued first and the draw left out this time, as before the interpreter.
        // A few ms waited where Metal has compiled the state before (~1 ms); a first compile (~110 ms)
        // not. Built ahead: one missed is waited for a second, once. Waited for till it was built, one took 9.3 s (four
        // 32:32 float targets, the machine running), and Red Dead Redemption took its GPU for hung and stopped.
        const u32 wait_ms = leaving_out ? 0 : !INTERP_BUILT_AHEAD ? 4 : interp_waited.insert(key).second ? 1000 : 0;
        bool waiting = false;
        const auto from = std::chrono::steady_clock::now();
        VkPipeline made = pack_take(key, true, waiting, true, wait_ms);
        if (!made && !waiting && interp_queue(r, true)) made = pack_take(key, true, waiting, true, wait_ms);
        if (wait_ms) ++job_now.states, job_now.state_ns += ns_since(from);
        if (made) return interp_pipelines[key] = made;
        *not_ready = true;
        ++interp_left_out;
        return VK_NULL_HANDLE;
    }
    const auto start = std::chrono::steady_clock::now();
    formats color{};
    for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(r.color[i]);
    const VkRenderPass pass = pass_for(color, r.msaa);
    if (!pass) {
        error = "xenos renderer: a render pass could not be made";
        return VK_NULL_HANDLE;
    }
    const VkPipeline p = make_interp(r, pass, unblended_of(r), interp_cache ? interp_cache : pipeline_cache);
    if (!p) {
        error = "xenos renderer: the shader interpreter's pipeline could not be made";
        return VK_NULL_HANDLE;
    }
    const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    ++interp_builds;
    interp_build_ns += ns;
    ++job_now.states, job_now.state_ns += ns;
    if (interp_lines < 200) {
        ++interp_lines;
        char stamp[16];
        wall_stamp(stamp);
        std::fprintf(stderr,
                     "[xenos] %s the shader interpreter's pipeline for a new state: %.1f ms (%llu built; prim %x mode %x mask %x depth %x "
                     "msaa %u restart %u wire %u depth export %u; colour %u %u %u %u; blend %08x %08x %08x %08x)\n",
                     stamp, ns / 1e6, static_cast<unsigned long long>(interp_builds), r.prim, r.mode, r.mask, r.depth, r.msaa, r.restart,
                     r.wire, r.depth_export, r.color[0], r.color[1], r.color[2], r.color[3], r.blend[0], r.blend[1], r.blend[2], r.blend[3]);
    }
    return interp_pipelines[key] = p;
}

u32 xenos_renderer::unblended_of(const recipe &r) {
    u32 unblended = 0;
    for (u32 i = 0; i < 4; ++i) {
        const u32 b = r.blend[i];
        const VkFormat color = static_cast<VkFormat>(r.color[i]);
        if (color != VK_FORMAT_UNDEFINED && (b & 0x1fff1fff) != 0x00010001 && !blendable(color)) {
            report_unmodelled("xenos renderer", "a draw blending into a colour format the device cannot blend: drawn unblended");
            unblended |= 1u << i;
        }
    }
    return unblended;
}

xenos_renderer::fixed_state xenos_renderer::fixed_state_of(const recipe &r, u32 unblended) {
    const u32 prim = r.prim, mode = r.mode, depth = r.depth, mask = r.mask;
    fixed_state s;
    auto &[primitives, restart, raster, depth_stencil, attachments, attachment_count, msaa, coverage] = s;
    msaa = r.msaa, coverage = (r.mode & 8) != 0;
    // A rectangle list is drawn as two triangles a rectangle (xenos.vert).
    primitives = prim == 8 ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST : topology(prim);
    restart = r.restart != 0;
    // PA_SU_SC_MODE_CNTL: bit 0 culls front faces, bit 1 back faces; bit 2 front faces are clockwise.
    raster.polygonMode = r.wire ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
    raster.cullMode = ((mode & 1) ? VK_CULL_MODE_FRONT_BIT : 0) | ((mode & 2) ? VK_CULL_MODE_BACK_BIT : 0);
    // A rectangle list is never culled (inferred; no source states it): Dishonored (17559) builds
    // the half-size depth its occlusion queries test from a rectangle drawn with back faces culled
    // and the face bit set (PA_SU_SC_MODE_CNTL 0x18006), its three corners (drawn in their own
    // order, xenos.vert) back-facing by the rules that hold for this renderer's triangles; on the
    // console it draws (Xenia's backends also leave non-polygon primitives unculled; whether its
    // rectangles count as polygons there was not found). Culled here, the half-size depth kept
    // the shadow maps' leftovers sharing its EDRAM (mostly the nearest depth), ~90% of the queries
    // counted none, and what they stood for went undrawn: the boat ride's heads among them.
    // XBOX360_RECT_CULL=1 (a bisecting aid): culled by the register, as before 2026-12-10.
    static const bool rect_cull = test_env("XBOX360_RECT_CULL") != nullptr;
    if (prim == 8 && !rect_cull) raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = (mode & 4) ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    // Clipping off (mode bit 4, recipe_of): depth clamped per fragment and nothing clipped at the near
    // and far planes, as the chip draws such primitives (Direct3D's fast clears, below 0).
    raster.depthClampEnable = (mode & 0x10) ? VK_TRUE : VK_FALSE;
    raster.depthBiasEnable = VK_TRUE; // each draw's slope factor (0: none); its constant is in the window transform (but for half a step of a rounded depth)
    raster.lineWidth = 1.0f;
    // RB_DEPTHCONTROL: stencil 0, z 1, z write 2, z function 4-6, stencil function 8-10, its fail,
    // pass and depth-fail operations 11-13, 14-16, 17-19 (Xenos's numbering is Vulkan's for both).
    depth_stencil.depthTestEnable = (depth & 2) != 0;
    // XBOX360_DEBUG_UNTESTED_EMPTY=1 (a bisecting aid): draws that write neither colour nor depth (an
    // occlusion query's box) drawn with no depth test, whether a query counts none for its test.
    static const bool untested_empty = test_env("XBOX360_DEBUG_UNTESTED_EMPTY") != nullptr;
    if (untested_empty && !(depth & 4) && !(mask & 0xffff)) depth_stencil.depthTestEnable = VK_FALSE;
    depth_stencil.depthWriteEnable = (depth & 2) && (depth & 4);
    depth_stencil.depthCompareOp = static_cast<VkCompareOp>((depth >> 4) & 7);
    // XBOX360_DEBUG_ZFUNC=control:function (a bisecting aid, hex control): draws whose RB_DEPTHCONTROL is
    // exactly `control` given z function `function` (0-7) instead.
    static const auto zfunc_override = [] {
        std::pair<u32, int> o{0, -1};
        if (const char *v = test_env("XBOX360_DEBUG_ZFUNC")) {
            unsigned control = 0;
            int function = -1;
            if (std::sscanf(v, "%x:%d", &control, &function) == 2) o = {control, function & 7};
        }
        return o;
    }();
    if (zfunc_override.second >= 0 && depth == zfunc_override.first)
        depth_stencil.depthCompareOp = static_cast<VkCompareOp>(zfunc_override.second);
    depth_stencil.stencilTestEnable = (depth & 1) != 0;
    depth_stencil.front.compareOp = static_cast<VkCompareOp>((depth >> 8) & 7);
    depth_stencil.front.failOp = static_cast<VkStencilOp>((depth >> 11) & 7);
    depth_stencil.front.passOp = static_cast<VkStencilOp>((depth >> 14) & 7);
    depth_stencil.front.depthFailOp = static_cast<VkStencilOp>((depth >> 17) & 7);
    depth_stencil.back = depth_stencil.front;
    // Bit 7: the back faces' own stencil, its function and operations in bits 20-31 as the front's.
    if (depth & 0x80) {
        depth_stencil.back.compareOp = static_cast<VkCompareOp>((depth >> 20) & 7);
        depth_stencil.back.failOp = static_cast<VkStencilOp>((depth >> 23) & 7);
        depth_stencil.back.passOp = static_cast<VkStencilOp>((depth >> 26) & 7);
        depth_stencil.back.depthFailOp = static_cast<VkStencilOp>((depth >> 29) & 7);
    }
    // RB_BLENDCONTROL0-3: colour source 0-4, function 5-7, destination 8-12; alpha the same from 16.
    // RB_COLOR_MASK: four bits a target. One state per colour attachment of the pass, up to the last
    // the draw uses (none written where unused).
    for (u32 i = 0; i < 4; ++i) {
        if (static_cast<VkFormat>(r.color[i]) == VK_FORMAT_UNDEFINED) continue;
        attachment_count = i + 1;
        VkPipelineColorBlendAttachmentState &attachment = attachments[i];
        const u32 b = r.blend[i];
        attachment.srcColorBlendFactor = blend_factor(b & 0x1f);
        attachment.colorBlendOp = blend_op((b >> 5) & 7);
        attachment.dstColorBlendFactor = blend_factor((b >> 8) & 0x1f);
        attachment.srcAlphaBlendFactor = blend_factor((b >> 16) & 0x1f);
        attachment.alphaBlendOp = blend_op((b >> 21) & 7);
        attachment.dstAlphaBlendFactor = blend_factor((b >> 24) & 0x1f);
        attachment.blendEnable = (b & 0x1fff1fff) != 0x00010001 && !((unblended >> i) & 1);
        attachment.colorWriteMask = (mask >> (4 * i)) & 0xf;
    }
    return s;
}

void xenos_renderer::set_state(VkCommandBuffer cb, const recipe &r, bool samples) {
    const fixed_state s = fixed_state_of(r, unblended_of(r));
    if (recorder && recorder->records(cb)) return recorder->put([vk = vk, s, samples](VkCommandBuffer to) { make_state(vk, to, s, samples); });
    make_state(vk, cb, s, samples);
}
void xenos_renderer::make_state(const vk_context *vk, VkCommandBuffer cb, const fixed_state &s, bool samples) {
    if (samples) {
        const VkSampleCountFlagBits count = samples_of(s.msaa);
        vk->CmdSetRasterizationSamples(cb, count);
        vk->CmdSetAlphaToCoverageEnable(cb, s.coverage);
        if (vk->sample_locations_2x) {
            vk->CmdSetSampleLocationsEnable(cb, count == VK_SAMPLE_COUNT_2_BIT);
            if (count == VK_SAMPLE_COUNT_2_BIT) vk->CmdSetSampleLocations(cb, &xenos_2x_places().sampleLocationsInfo);
        }
    }
    vk->CmdSetPrimitiveTopology(cb, s.topology);
    vk->CmdSetPrimitiveRestartEnable(cb, s.restart);
    vk->CmdSetPolygonMode(cb, s.raster.polygonMode);
    vk->CmdSetCullMode(cb, s.raster.cullMode);
    vk->CmdSetFrontFace(cb, s.raster.frontFace);
    if (vk->depth_clamp) vk->CmdSetDepthClampEnable(cb, s.raster.depthClampEnable);
    vk->CmdSetDepthTestEnable(cb, s.depth_stencil.depthTestEnable);
    vk->CmdSetDepthWriteEnable(cb, s.depth_stencil.depthWriteEnable);
    vk->CmdSetDepthCompareOp(cb, s.depth_stencil.depthCompareOp);
    vk->CmdSetStencilTestEnable(cb, s.depth_stencil.stencilTestEnable);
    const auto stencil = [&](VkStencilFaceFlags face, const VkStencilOpState &o) { vk->CmdSetStencilOp(cb, face, o.failOp, o.passOp, o.depthFailOp, o.compareOp); };
    stencil(VK_STENCIL_FACE_FRONT_BIT, s.depth_stencil.front);
    stencil(VK_STENCIL_FACE_BACK_BIT, s.depth_stencil.back);
    if (!s.attachment_count) return;
    VkBool32 enables[4]{};
    VkColorBlendEquationEXT equations[4]{};
    VkColorComponentFlags masks[4]{};
    for (u32 i = 0; i < s.attachment_count; ++i) {
        const VkPipelineColorBlendAttachmentState &a = s.attachments[i];
        enables[i] = a.blendEnable;
        equations[i] = {a.srcColorBlendFactor, a.dstColorBlendFactor, a.colorBlendOp, a.srcAlphaBlendFactor, a.dstAlphaBlendFactor, a.alphaBlendOp};
        masks[i] = a.colorWriteMask;
    }
    vk->CmdSetColorBlendEnable(cb, 0, s.attachment_count, enables);
    vk->CmdSetColorBlendEquation(cb, 0, s.attachment_count, equations);
    vk->CmdSetColorWriteMask(cb, 0, s.attachment_count, masks);
}

// What a pipeline leaves to the draw; `open`: all of make_state's too, `samples`: with its samples.
std::vector<VkDynamicState> xenos_renderer::dynamic_states(bool open, bool colour, bool samples) const {
    std::vector<VkDynamicState> states = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
                                          VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
                                          VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_DEPTH_BIAS};
    if (!open) return states;
    states.insert(states.end(),
                  {VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY_EXT, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE_EXT, VK_DYNAMIC_STATE_POLYGON_MODE_EXT,
                   VK_DYNAMIC_STATE_CULL_MODE_EXT, VK_DYNAMIC_STATE_FRONT_FACE_EXT, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT,
                   VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE_EXT, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE_EXT,
                   VK_DYNAMIC_STATE_STENCIL_OP_EXT});
    if (vk->depth_clamp) states.push_back(VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT);
    if (colour)
        states.insert(states.end(), {VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT, VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT,
                                     VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT});
    if (samples) {
        states.insert(states.end(), {VK_DYNAMIC_STATE_RASTERIZATION_SAMPLES_EXT, VK_DYNAMIC_STATE_ALPHA_TO_COVERAGE_ENABLE_EXT});
        if (vk->sample_locations_2x) states.insert(states.end(), {VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_ENABLE_EXT, VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_EXT});
    }
    return states;
}

VkPipeline xenos_renderer::make_pipeline(const recipe &r, VkShaderModule vs, VkShaderModule ps, VkRenderPass pass, u32 unblended,
                                         VkPipelineCache cache, VkPipelineLayout with, bool only_held) const {
    // (Every general variant in the interpreter's layout where one may stand beside its vertex stage: general_mixed.)
    if (!with && general_mixed && (r.depth_export & INPUTS_KEPT)) with = interp_layout;
    const bool of_interpreter = with && with == interp_layout;
    const fixed_state fixed = fixed_state_of(r, unblended);
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", nullptr};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, ps, "main", nullptr};
    VkPipelineVertexInputStateCreateInfo vertex_input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = fixed.topology;
    assembly.primitiveRestartEnable = fixed.restart;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    VkPipelineMultisampleStateCreateInfo multisample = multisample_of(vk, r.msaa);
    multisample.alphaToCoverageEnable = (r.mode & 8) != 0;
    VkPipelineColorBlendStateCreateInfo blending{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blending.attachmentCount = fixed.attachment_count;
    blending.pAttachments = fixed.attachments.data();
    // (A general variant's state the draw's, where general_open: every one with INPUTS_KEPT, those compiled ahead for the driver too.)
    const std::vector<VkDynamicState> states = dynamic_states((of_interpreter && interp_dynamic) || (general_open && !with && (r.depth_export & INPUTS_KEPT)),
                                                              fixed.attachment_count != 0, false);
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = static_cast<u32>(states.size());
    dynamic.pDynamicStates = states.data();
    VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    // (The interpreter's are optimized like any other. They were not while AMD's Windows compiler took 20 s over the first of them.
    // Unoptimized it gives them more registers, half the pixels in work and scratch memory: four times the GPU time. And positions
    // off by their last bit from those of the draws' own pipelines: with the two mixed in a frame, a depth test for equal failed
    // along the edges.)
    // (No pixel shader where the draw writes no colour and drops no pixel: no_pixel_stage.)
    bool colour = false;
    for (u32 i = 0; i < fixed.attachment_count; ++i) colour |= fixed.attachments[i].colorWriteMask != 0;
    gi.stageCount = no_pixel_stage && !of_interpreter && !colour && (r.depth_export & EARLY_TESTS) ? 1 : 2;
    gi.pStages = stages;
    gi.pVertexInputState = &vertex_input;
    gi.pInputAssemblyState = &assembly;
    gi.pViewportState = &viewport;
    gi.pRasterizationState = &fixed.raster;
    gi.pMultisampleState = &multisample;
    gi.pColorBlendState = &blending;
    gi.pDepthStencilState = &fixed.depth_stencil;
    gi.pDynamicState = &dynamic;
    gi.layout = with ? with : layout;
    gi.renderPass = pass;
    // (`only_held`: none where the driver would have to compile, VK_PIPELINE_COMPILE_REQUIRED.)
    if (only_held) gi.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT_EXT;
    VkPipeline p{};
    if (vkCreateGraphicsPipelines(device, cache, 1, &gi, nullptr, &p) != VK_SUCCESS || !p) return VK_NULL_HANDLE;
    // XBOX360_SHADER_ISA=folder (with VK_AMD_shader_info): each pipeline's shaders' statistics and disassembly, by hash.
    static const char *isa = test_env("XBOX360_SHADER_ISA");
    static const auto info = isa ? reinterpret_cast<PFN_vkGetShaderInfoAMD>(vkGetDeviceProcAddr(device, "vkGetShaderInfoAMD")) : nullptr;
    if (info)
        for (const VkShaderStageFlagBits stage : {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT}) {
            VkShaderStatisticsInfoAMD stats{};
            size_t n = sizeof stats, bytes = 0;
            info(device, p, stage, VK_SHADER_INFO_TYPE_STATISTICS_AMD, &n, &stats);
            if (info(device, p, stage, VK_SHADER_INFO_TYPE_DISASSEMBLY_AMD, &bytes, nullptr) != VK_SUCCESS) continue;
            std::string text(bytes, 0);
            info(device, p, stage, VK_SHADER_INFO_TYPE_DISASSEMBLY_AMD, &bytes, text.data());
            char path[512];
            std::snprintf(path, sizeof path, "%s/%s_%016llx.txt", isa, stage == VK_SHADER_STAGE_VERTEX_BIT ? "vs" : "ps",
                          static_cast<unsigned long long>(stage == VK_SHADER_STAGE_VERTEX_BIT ? r.vs : r.ps));
            if (of_interpreter)
                std::snprintf(path, sizeof path, "%s/%s_interp_%u_d%u_p%u.txt", isa, stage == VK_SHADER_STAGE_VERTEX_BIT ? "vs" : "ps",
                              stage == VK_SHADER_STAGE_VERTEX_BIT ? r.interpolators : r.param_gen, r.depth_export, r.prim);
            if (FILE *f = std::fopen(path, "wb")) {
                std::fprintf(f, "; vgprs %u, sgprs %u, scratch %zu bytes\n", stats.resourceUsage.numUsedVgprs, stats.resourceUsage.numUsedSgprs,
                             static_cast<size_t>(stats.resourceUsage.scratchMemUsageInBytes));
                std::fwrite(text.data(), 1, text.size(), f);
                std::fclose(f);
            }
        }
    return p;
}

u64 xenos_renderer::part_key(const recipe &r, part which) {
    u64 h = 0xcbf29ce484222325ull ^ which;
    const auto add = [&](std::initializer_list<u64> values) {
        for (const u64 v : values) h = (h ^ v) * 0x100000001b3ull, h ^= h >> 31;
    };
    if (r.depth_export & OPEN_STATE) add({OPEN_STATE});
    if (which == VERTEX_INPUT) {
        add({r.prim, r.restart});
        return h;
    }
    add({r.mode, r.msaa, r.color[0], r.color[1], r.color[2], r.color[3]});
    if (which == VERTEX_HALF) add({r.vs, r.prim == 8, r.depth_export & GUARDS_KNOWN, r.vs_guards, r.depth, r.prim, r.wire});
    if (which == PIXEL_HALF) {
        add({r.ps, r.interpolators, r.param_gen, r.depth_export, r.ps_guards, r.depth, r.mask});
        for (const u16 f : r.fetches) add({f});
    }
    if (which == OUTPUTS) add({r.blend[0], r.blend[1], r.blend[2], r.blend[3], r.mask, r.depth_export});
    return h;
}

bool xenos_renderer::draws_pixels(const recipe &r, u32 unblended) const {
    if (!no_pixel_stage || !(r.depth_export & EARLY_TESTS)) return true;
    const fixed_state fixed = fixed_state_of(r, unblended);
    for (u32 i = 0; i < fixed.attachment_count; ++i)
        if (fixed.attachments[i].colorWriteMask) return true;
    return false;
}

VkPipeline xenos_renderer::make_interp(const recipe &r, VkRenderPass pass, u32 unblended, VkPipelineCache cache) const {
    // XBOX360_INTERP_JOINED=0: whole ones, as where parts are not linked fast.
    static const char *joined = test_env("XBOX360_INTERP_JOINED");
    if (fast_linking != 1 || !interp_dynamic || !cache || (joined && *joined == '0'))
        return make_pipeline(r, interp_vertex(r), interp_pixel(r), pass, unblended, cache, interp_layout);
    const u32 kind = r.depth_export & ROUNDS_DEPTH ? 2 : r.depth_export & 3 ? 1 : 0;
    const auto code = [&](part which, VkShaderModule module, u32 at) {
        const std::lock_guard one(interp_code[at]);
        return make_part(r, which, module, pass, unblended, cache, interp_layout);
    };
    VkPipeline parts[4] = {make_part(r, VERTEX_INPUT, VK_NULL_HANDLE, pass, unblended, cache, interp_layout),
                           code(VERTEX_HALF, interp_vertex(r), r.prim == 8 ? 3 : r.interpolators),
                           code(PIXEL_HALF, interp_pixel(r), 4 + 3 * r.param_gen + kind),
                           make_part(r, OUTPUTS, VK_NULL_HANDLE, pass, unblended, cache, interp_layout)};
    VkPipeline p{};
    if (parts[0] && parts[1] && parts[2] && parts[3]) {
        VkPipelineLibraryCreateInfoKHR from{VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, nullptr, 4, parts};
        VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &from};
        gi.layout = interp_layout;
        if (vkCreateGraphicsPipelines(device, cache, 1, &gi, nullptr, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    }
    for (const VkPipeline part : parts)
        if (part) vkDestroyPipeline(device, part, nullptr);
    return p ? p : make_pipeline(r, interp_vertex(r), interp_pixel(r), pass, unblended, cache, interp_layout);
}

VkPipeline xenos_renderer::make_part(const recipe &r, part which, VkShaderModule module, VkRenderPass pass, u32 unblended, VkPipelineCache cache,
                                     VkPipelineLayout with) const {
    const fixed_state fixed = fixed_state_of(r, unblended);
    VkGraphicsPipelineLibraryCreateInfoEXT library{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
    VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, module, "main", nullptr};
    VkPipelineVertexInputStateCreateInfo vertex_input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = fixed.topology;
    assembly.primitiveRestartEnable = fixed.restart;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    const bool open = with || (r.depth_export & OPEN_STATE), samples_set = open && !with && vk->dynamic_samples;
    // (Set while drawing, they are ignored here; the same for all, as RADV compiled a program again for the other coverage.)
    VkPipelineMultisampleStateCreateInfo multisample = multisample_of(vk, samples_set ? 0 : r.msaa);
    multisample.alphaToCoverageEnable = !samples_set && (r.mode & 8);
    VkPipelineColorBlendStateCreateInfo blending{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blending.attachmentCount = fixed.attachment_count;
    blending.pAttachments = fixed.attachments.data();
    // (make_pipeline's.)
    const std::vector<VkDynamicState> states = dynamic_states(open, fixed.attachment_count != 0, samples_set);
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = static_cast<u32>(states.size());
    dynamic.pDynamicStates = states.data();
    VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &library};
    gi.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
    // A pixel half stands in until the draw's own whole pipeline is there, and a draw may stand still for it: without the driver's
    // optimizations it is there sooner. 732 of them in Rise of the Tomb Raider's first start on a Steam Deck: 48 s of work for 69, and
    // draws waited 0.9 s for 1.8. (Not a vertex half: its positions would differ in their last bits from the whole one's.)
    // XBOX360_HALVES_QUICK=0: optimized.
    static const char *quick = test_env("XBOX360_HALVES_QUICK");
    if (which == PIXEL_HALF && open && !with && !(quick && *quick == '0')) gi.flags |= VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT;
    gi.pDynamicState = &dynamic;
    switch (which) {
        case VERTEX_INPUT:
            library.flags = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT;
            gi.pVertexInputState = &vertex_input;
            gi.pInputAssemblyState = &assembly;
            break;
        case VERTEX_HALF:
            library.flags = VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;
            stage.stage = VK_SHADER_STAGE_VERTEX_BIT;
            gi.pViewportState = &viewport;
            gi.pRasterizationState = &fixed.raster;
            break;
        case PIXEL_HALF:
            library.flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT;
            gi.pDepthStencilState = &fixed.depth_stencil;
            gi.pMultisampleState = &multisample;
            break;
        case OUTPUTS:
            library.flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;
            gi.pColorBlendState = &blending;
            gi.pMultisampleState = &multisample;
            break;
        case WHOLE:
        case EXPORT: return VK_NULL_HANDLE;
    }
    if (module) gi.stageCount = 1, gi.pStages = &stage;
    if (which != VERTEX_INPUT) gi.layout = with ? with : open ? open_layout() : layout, gi.renderPass = pass;
    VkPipeline p{};
    return vkCreateGraphicsPipelines(device, cache, 1, &gi, nullptr, &p) == VK_SUCCESS ? p : VK_NULL_HANDLE;
}

VkPipeline xenos_renderer::linked_pipeline(const recipe &r, u64 key, bool ask) {
    if (const auto found = linked.find(key); found != linked.end()) return found->second.p;
    formats color{};
    for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(r.color[i]);
    const VkRenderPass pass = pass_for(color, r.msaa);
    if (!pass) return VK_NULL_HANDLE;
    const u32 unblended = unblended_of(r);
    // (Both asked for, whichever is missing.)
    const VkPipeline vertex = pack_half(r, VERTEX_HALF, pass, unblended, ask), pixel = pack_half(r, PIXEL_HALF, pass, unblended, ask);
    if (!vertex || !pixel) {
        // Without the early tests the draw's pixels are the same: those halves will do where they are built.
        if (!vertex || !(r.depth_export & EARLY_TESTS)) return VK_NULL_HANDLE;
        recipe plain = r;
        plain.depth_export &= ~EARLY_TESTS;
        const VkPipeline p = linked_pipeline(plain, plain.key(), false);
        link_plain_draws += p != VK_NULL_HANDLE;
        return p;
    }
    const VkPipeline p = link_halves(r, pass, unblended, vertex, pixel);
    if (p) linked[key] = {p, batch_builds};
    return p;
}

VkPipeline xenos_renderer::link_halves(const recipe &r, VkRenderPass pass, u32 unblended, VkPipeline vertex, VkPipeline pixel) {
    const auto start = std::chrono::steady_clock::now();
    const auto small = [&](part which) {
        auto [at, fresh] = small_parts.try_emplace(part_key(r, which));
        if (fresh) at->second = make_part(r, which, VK_NULL_HANDLE, pass, unblended, VK_NULL_HANDLE);
        return at->second;
    };
    const VkPipeline parts[4] = {small(VERTEX_INPUT), vertex, pixel, small(OUTPUTS)};
    if (!parts[0] || !parts[3]) return VK_NULL_HANDLE;
    VkPipelineLibraryCreateInfoKHR from{VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, nullptr, 4, parts};
    VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &from};
    gi.layout = r.depth_export & OPEN_STATE ? open_layout() : layout;
    VkPipeline p{};
    if (vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gi, nullptr, &p) != VK_SUCCESS || !p) return VK_NULL_HANDLE;
    ++links_made;
    link_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    return p;
}

void xenos_renderer::say_links() {
    const auto now = std::chrono::steady_clock::now();
    if (link_said == std::chrono::steady_clock::time_point{}) link_said = now;
    if (now - link_said < std::chrono::minutes(1)) return;
    if (link_draws != link_said_draws) {
        char stamp[16];
        wall_stamp(stamp);
        std::fprintf(stderr, "[xenos] %s the last minute's draws on linked pipelines: %llu, %llu of them on open ones, of %llu commands\n", stamp,
                     static_cast<unsigned long long>(link_draws - link_said_draws), static_cast<unsigned long long>(open_draws - open_said_draws),
                     static_cast<unsigned long long>(link_commands - link_said_commands));
    }
    link_said = now, link_said_draws = link_draws, open_said_draws = open_draws, link_said_commands = link_commands;
}

bool xenos_renderer::filterable(VkFormat format) {
    if (format == TARGET_FORMAT) return true;
    if (const auto found = filterable_formats.find(format); found != filterable_formats.end()) return found->second;
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(vk->phys, format, &fp);
    return filterable_formats[format] = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
}

VkFormat xenos_renderer::sixteen_words(const u32 *fetch) {
    const u32 words = X::texture_sixteen_words(fetch);
    const VkFormat as = words == 2 ? VK_FORMAT_R16G16B16A16_SNORM : VK_FORMAT_R16G16B16A16_UNORM;
    return words && filterable(as) ? as : VK_FORMAT_UNDEFINED;
}

bool xenos_renderer::float_filterable() {
    if (float_filter < 0) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(vk->phys, VK_FORMAT_R32_SFLOAT, &fp);
        float_filter = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? 1 : 0;
    }
    return float_filter == 1;
}

VkFormat xenos_renderer::as16_format() {
    if (as16_filter < 0) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(vk->phys, VK_FORMAT_R16G16B16A16_UNORM, &fp);
        as16_filter = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? 1 : 0;
        if (!as16_filter)
            report_unmodelled("xenos renderer", "\"as 16:16:16:16\" textures as 16-bit float: the device cannot filter 16-bit unsigned normalised");
    }
    return as16_filter ? VK_FORMAT_R16G16B16A16_UNORM : VK_FORMAT_R16G16B16A16_SFLOAT;
}

VkSampler xenos_renderer::sampler(const u32 *fetch, bool nearest_only) {
    // Clamps (dword 0, bits 10-12 x, 13-15 y) and filters (dword 3, bits 19-20 magnification,
    // 21-22 minification): the capture refused the rest. `nearest_only`: a format the device
    // cannot filter (32-bit float on some), sampled nearest (reported).
    // The mip filter (dword 3 bits 23-24: 0 point, 1 linear) and the anisotropy (bits 25-27: 0
    // off, 1-5 up to 1, 2, 4, 8, 16 to 1; Xenia's AnisoFilter) too: a texture's levels are its
    // image view's, which clamps the level of detail to them (one where it has its base alone).
    u32 key = ((fetch[0] >> 10) & 0x3f) | (((fetch[3] >> 19) & 0xf) << 6) | (((fetch[3] >> 23) & 1) << 10) |
              (std::min<u32>((fetch[3] >> 25) & 7, 5) << 11);
    // A border clamp's colour (dword 5 bits 0-1: 0 black, 1 white, 2 and 3 the YUV blacks, taken as
    // black), keyed only where a border is sampled.
    const bool border = ((fetch[0] >> 10) & 7) >= 6 || ((fetch[0] >> 13) & 7) >= 6;
    if (border) key |= ((fetch[5] & 3) == 1 ? 1u : 0u) << 14 | 1u << 15;
    // The constant's mip range (dword 4: the finest level allowed bits 2-5, the coarsest 6-9): the LOD
    // clamped to it.
    key |= ((fetch[4] >> 2) & 0xffu) << 16;
    if (nearest_only && ((key >> 6) & 0x1f)) {
        report_unmodelled("xenos renderer", "a 32-bit float texture filtered linearly where the device cannot: sampled nearest");
        key &= ~(0x1fu << 6);
    }
    auto &recent = samplers_recent[(key ^ key >> 8 ^ key >> 16) & (samplers_recent.size() - 1)];
    if (recent.second && recent.first == key) return recent.second;
    if (const auto found = samplers.find(key); found != samplers.end()) return recent = {key, found->second}, found->second;
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = ((key >> 6) & 3) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.minFilter = ((key >> 8) & 3) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = ((key >> 10) & 1) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = address_mode((fetch[0] >> 10) & 7);
    si.addressModeV = address_mode((fetch[0] >> 13) & 7);
    si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.borderColor = (key >> 14) & 1 ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    si.minLod = static_cast<float>((key >> 16) & 0xf);
    si.maxLod = static_cast<float>(std::max((key >> 16) & 0xf, (key >> 20) & 0xf));
    if (const u32 aniso = (key >> 11) & 7; aniso > 1 && vk->sampler_anisotropy && si.minFilter == VK_FILTER_LINEAR) {
        si.anisotropyEnable = VK_TRUE;
        si.maxAnisotropy = std::min(static_cast<float>(1u << (aniso - 1)), vk->props.limits.maxSamplerAnisotropy);
    }
    VkSampler s{};
    vkCreateSampler(device, &si, nullptr, &s);
    return samplers[key] = s;
}

void xenos_renderer::trim_textures() {
    // Between batches: those unused for TEXTURE_IDLE batches, then the least recently used while
    // over the limit; never one a batch in flight may read.
    if (batch_number % 64 == 0)
        for (auto it = texture_cache.begin(); it != texture_cache.end();) {
            if (it->second.used + TEXTURE_IDLE + in_flight_most < batch_number) {
                texture_cache_bytes -= it->second.bytes;
                free_image(it->second.img);
                it = texture_cache.erase(it);
            } else {
                ++it;
            }
        }
    while (texture_cache_bytes > TEXTURE_CACHE_LIMIT) {
        auto oldest = texture_cache.begin();
        for (auto it = texture_cache.begin(); it != texture_cache.end(); ++it)
            if (it->second.used < oldest->second.used) oldest = it;
        if (oldest == texture_cache.end() || oldest->second.used + in_flight_most >= batch_number) break;
        texture_cache_bytes -= oldest->second.bytes;
        free_image(oldest->second.img);
        texture_cache.erase(oldest);
    }
}

// XBOX360_RESOLVE_DUMP=folder: a traced resolve's rectangle as a PPM there, in resolve order: an
// 8:8:8:8 target's red, green and blue (its alpha beside it, a PGM); a 32-bit float target's value
// as grey (0 to 1).
void xenos_renderer::dump_resolve(const readback &c, const u32 *pixels) {
    static const char *folder = test_env("XBOX360_RESOLVE_DUMP");
    if (!folder) return;
    const bool is_float = c.is_float;
    char path[512];
    std::snprintf(path, sizeof path, "%s/r%05u_%08x_%ux%u_at%u_%u%s.ppm", folder, dumped_resolves++, c.address,
                  c.rect_w, c.rect_h, c.rect_x, c.rect_y, is_float ? "_f32" : "");
    FILE *f = std::fopen(path, "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%u %u\n255\n", c.rect_w, c.rect_h);
    std::vector<u8> row(size_t{c.rect_w} * 3);
    for (u32 y = 0; y < c.rect_h; ++y) {
        for (u32 x = 0; x < c.rect_w; ++x) {
            const u32 v = pixels[y * c.rect_w + x];
            if (is_float) {
                const u8 g = static_cast<u8>(std::clamp(std::bit_cast<float>(v), 0.0f, 1.0f) * 255.0f + 0.5f);
                row[3 * x] = row[3 * x + 1] = row[3 * x + 2] = g;
            } else {
                row[3 * x] = v & 0xff;
                row[3 * x + 1] = (v >> 8) & 0xff;
                row[3 * x + 2] = (v >> 16) & 0xff;
            }
        }
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
    if (is_float) return;
    // An 8:8:8:8 target's alpha beside it, as grey.
    std::snprintf(path, sizeof path, "%s/r%05u_%08x_%ux%u_at%u_%u_alpha.pgm", folder, dumped_resolves - 1, c.address, c.rect_w, c.rect_h,
                  c.rect_x, c.rect_y);
    if (!(f = std::fopen(path, "wb"))) return;
    std::fprintf(f, "P5\n%u %u\n255\n", c.rect_w, c.rect_h);
    std::vector<u8> alpha(size_t{c.rect_w} * c.rect_h);
    for (size_t i = 0; i < alpha.size(); ++i) alpha[i] = static_cast<u8>(pixels[i] >> 24);
    std::fwrite(alpha.data(), 1, alpha.size(), f);
    std::fclose(f);
}

// XBOX360_RESOLVE_DUMP: a 64-bit target's traced resolve as a PPM of its red, green and blue (each
// half times the resolve's 2^bias, 0 to 1), its alpha beside it as a PGM.
void xenos_renderer::dump_wide_resolve(const readback &c, const u16 *halves, float scale) {
    static const char *folder = test_env("XBOX360_RESOLVE_DUMP");
    if (!folder) return;
    char path[512];
    std::snprintf(path, sizeof path, "%s/r%05u_%08x_%ux%u_at%u_%u_f16.ppm", folder, dumped_resolves++, c.address, c.rect_w, c.rect_h,
                  c.rect_x, c.rect_y);
    FILE *f = std::fopen(path, "wb");
    if (!f) return;
    const auto unit = [&](u16 h) {
        const float v = half_to_float(h) * scale;
        return static_cast<u8>(std::clamp(std::isnan(v) ? 0.0f : v, 0.0f, 1.0f) * 255.0f + 0.5f);
    };
    std::fprintf(f, "P6\n%u %u\n255\n", c.rect_w, c.rect_h);
    std::vector<u8> rgb(size_t{c.rect_w} * c.rect_h * 3), alpha(size_t{c.rect_w} * c.rect_h);
    for (size_t i = 0; i < alpha.size(); ++i) {
        for (int k = 0; k < 3; ++k) rgb[3 * i + k] = unit(halves[4 * i + k]);
        alpha[i] = unit(halves[4 * i + 3]);
    }
    std::fwrite(rgb.data(), 1, rgb.size(), f);
    std::fclose(f);
    // The halves themselves (four a pixel, the host's order), for a look at NaNs and infinities.
    std::snprintf(path, sizeof path, "%s/r%05u_%08x_%ux%u_at%u_%u.f16", folder, dumped_resolves - 1, c.address, c.rect_w, c.rect_h, c.rect_x,
                  c.rect_y);
    if ((f = std::fopen(path, "wb"))) {
        std::fwrite(halves, 2, alpha.size() * 4, f);
        std::fclose(f);
    }
    std::snprintf(path, sizeof path, "%s/r%05u_%08x_%ux%u_at%u_%u_f16_alpha.pgm", folder, dumped_resolves - 1, c.address, c.rect_w,
                  c.rect_h, c.rect_x, c.rect_y);
    if (!(f = std::fopen(path, "wb"))) return;
    std::fprintf(f, "P5\n%u %u\n255\n", c.rect_w, c.rect_h);
    std::fwrite(alpha.data(), 1, alpha.size(), f);
    std::fclose(f);
}

// A resolve's rectangle into RAM (`out`, its destination's first byte) from the GPU's encoding of
// its macro tiles: each 32x32-texel tile wholly inside the rectangle copied at once, the edges' texels
// one by one. With `check` (the CPU's conversion of the same, XBOX360_VERIFY_ENCODE), the texels are
// compared with it first: the count that differ.
u32 xenos_renderer::store_encoded(const readback &r, u8 *out, const u8 *check) {
    const auto *enc = static_cast<const u8 *>(r.encoded.mapped);
    vmaInvalidateAllocation(vk->allocator, r.encoded.allocation, 0, VK_WHOLE_SIZE);
    const u32 format = (r.info >> 7) & 0x3f;
    // The destination format's texel (the 16-bit formats two bytes, 8 one, 16:16:16:16 and 32:32 eight).
    const u32 log2b = X::texel_bytes_log2(format), texel = 1u << log2b, tile = 1024u << log2b;
    const u32 per_row = ((r.pitch + 31) & ~31u) >> 5;
    const size_t limit = size_t{r.extent}, from = r.encoded_from, end = from + r.encoded.size;
    const u32 x_end = r.rect_x + r.rect_w, y_end = r.rect_y + r.rect_h;
    u32 differ = 0;
    if (!r.rect_w || !r.rect_h) return 0;
    // XBOX360_ENCODE_SKIPS=1: each resolve whose rectangle's texels were not all stored (outside the
    // range read back, or past its extent), its first 300.
    static const bool count_skips = test_env("XBOX360_ENCODE_SKIPS") != nullptr;
    u64 skipped_range = 0, skipped_limit = 0;
    const auto report_skips = [&] {
        static u32 reported = 0;
        if (!count_skips || (!skipped_range && !skipped_limit) || reported >= 300) return;
        ++reported;
        std::fprintf(stderr, "[xenos renderer] encode skips: resolve into %08x format %u pitch %u rect (%u,%u) %ux%u extent %08x read %08zx+%08zx: "
                             "%llu texels outside the range read, %llu past the extent\n",
                     r.address, format, r.pitch, r.rect_x, r.rect_y, r.rect_w, r.rect_h, r.extent, from, static_cast<size_t>(r.encoded.size),
                     static_cast<unsigned long long>(skipped_range), static_cast<unsigned long long>(skipped_limit));
    };
    if (log2b < 2) {
        // One- and two-byte texels: a 32x32 tile's bytes interleave with its neighbours' (each spans
        // 2.5 or 3 KB), and a texel shares its 32-bit word, so each texel's bytes are merged into
        // RAM's word as the endian mode places them there (the CPU's conversion does the same).
        const u32 mode = r.info & 3;
        const auto swap = [&](u32 v) {
            switch (mode) {
                case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
                case 2: return std::byteswap(v);
                case 3: return (v << 16) | (v >> 16);
                default: return v;
            }
        };
        const u32 ones = (1u << (8u << log2b)) - 1;
        for (u32 y = r.rect_y; y < y_end; ++y)
            for (u32 x = r.rect_x; x < x_end; ++x) {
                const size_t t = size_t{X::tiled_offset_2d(x, y, r.pitch, log2b)} << log2b, w = t & ~size_t{3};
                if (w + 4 > limit) { ++skipped_limit; continue; }
                if (w < from || w + 4 > end) { ++skipped_range; continue; }
                const u32 mask = swap(ones << (8 * static_cast<u32>(t & 3)));
                u32 e, o;
                std::memcpy(&e, enc + (w - from), 4);
                std::memcpy(&o, out + w, 4);
                if (check) {
                    u32 c;
                    std::memcpy(&c, check + w, 4);
                    differ += ((c ^ e) & mask) != 0;
                }
                o = (o & ~mask) | (e & mask);
                std::memcpy(out + w, &o, 4);
            }
        jsm::g_ram_write_log.note(out, limit);
        report_skips();
        return differ;
    }
    for (u32 my = r.rect_y >> 5; my <= (y_end - 1) >> 5; ++my) {
        const u32 y0 = std::max(r.rect_y, my << 5), y1 = std::min(y_end, (my + 1) << 5);
        for (u32 mx = r.rect_x >> 5; mx <= (x_end - 1) >> 5; ++mx) {
            const u32 x0 = std::max(r.rect_x, mx << 5), x1 = std::min(x_end, (mx + 1) << 5);
            const size_t at = size_t{mx + my * per_row} * tile;
            if (x1 - x0 == 32 && y1 - y0 == 32 && at >= from && at + tile <= std::min(limit, end)) {
                if (check && std::memcmp(check + at, enc + (at - from), tile))
                    for (u32 k = 0; k < tile; k += texel) differ += std::memcmp(check + at + k, enc + (at - from) + k, texel) != 0;
                std::memcpy(out + at, enc + (at - from), tile);
                continue;
            }
            for (u32 y = y0; y < y1; ++y)
                for (u32 x = x0; x < x1; ++x) {
                    const size_t t = size_t{X::tiled_offset_2d(x, y, r.pitch, log2b)} << log2b;
                    if (t + texel > limit) { ++skipped_limit; continue; }
                    if (t < from || t + texel > end) { ++skipped_range; continue; }
                    if (check) differ += std::memcmp(check + t, enc + (t - from), texel) != 0;
                    std::memcpy(out + t, enc + (t - from), texel);
                }
        }
    }
    // A store from this host thread, which the layer's protection does not see: noted.
    jsm::g_ram_write_log.note(out, limit);
    report_skips();
    return differ;
}

// A target's layout change (its colour, or its depth and stencil).
//
// AMD keeps depth as planes over 8x8 blocks, and its texture units read them so, at the standard sample
// positions, whatever a pipeline placed: 2x depth read back came half a pixel off wherever a block was
// still a plane, and the 1x passes that test against it failed there (Mass Effect: people drawn black
// in 8x8 blocks). The driver unpacks depth only for a queue that cannot read planes; so such depth,
// before it is read, is handed to another queue family and taken back (unpack_family).
void xenos_renderer::target_barrier(VkCommandBuffer cb, const target &t, VkImageLayout from, VkImageLayout to, VkAccessFlags src_access,
                                    VkAccessFlags dst_access, VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage) const {
    if (!t.depth) return image_barrier(cb, t.img.handle, from, to, src_access, dst_access, src_stage, dst_stage);
    const bool placed = vk->sample_locations_2x && t.samples == VK_SAMPLE_COUNT_2_BIT;
    if (placed && unpack_family != VK_QUEUE_FAMILY_IGNORED && from == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
        to != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
        constexpr VkImageLayout between = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        depth_barrier(cb, t.img.handle, placed, from, between, src_access, 0, src_stage, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, vk->queue_family, unpack_family);
        depth_barrier(cb, t.img.handle, placed, between, to, 0, dst_access, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, dst_stage, unpack_family, vk->queue_family);
        return;
    }
    depth_barrier(cb, t.img.handle, placed, from, to, src_access, dst_access, src_stage, dst_stage);
}

// XBOX360_TARGET_DUMP=folder,n,...: a draw's single-sampled depth target as its depth (floats) and
// stencil, and its first colour target if 8:8:8:8, copied out before it draws.
template <typename F>
void xenos_renderer::dump_targets(VkCommandBuffer cb, in_flight &slot, u32 draw, target *colour, target *zt, F &&end_pass) {
    in_flight::target_dump d;
    d.draw = draw;
    end_pass();
    const VkAccessFlags ds = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    const VkPipelineStageFlags tests = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    if (zt && zt->samples == VK_SAMPLE_COUNT_1_BIT && depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT &&
        make_buffer(VkDeviceSize{4} * zt->width * zt->height, VK_BUFFER_USAGE_TRANSFER_DST_BIT, d.depth) &&
        make_buffer((VkDeviceSize{zt->width} * zt->height + 3) & ~VkDeviceSize{3}, VK_BUFFER_USAGE_TRANSFER_DST_BIT, d.stencil)) {
        d.width = zt->width, d.height = zt->height;
        target_barrier(cb, *zt, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ds,
                      VK_ACCESS_TRANSFER_READ_BIT, tests, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy r{};
        r.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
        r.imageExtent = {zt->width, zt->height, 1};
        vkCmdCopyImageToBuffer(cb, zt->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.depth.handle, 1, &r);
        r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
        vkCmdCopyImageToBuffer(cb, zt->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.stencil.handle, 1, &r);
        target_barrier(cb, *zt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                      VK_ACCESS_TRANSFER_READ_BIT, ds, VK_PIPELINE_STAGE_TRANSFER_BIT, tests);
    }
    const bool half = colour && colour->img.format == VK_FORMAT_R16G16B16A16_SFLOAT;
    const bool f32 = colour && colour->img.format == VK_FORMAT_R32G32B32A32_SFLOAT;
    const bool unorm16 = colour && colour->img.format == VK_FORMAT_R16G16B16A16_UNORM;
    if (colour && colour->samples == VK_SAMPLE_COUNT_1_BIT && (colour->img.format == TARGET_FORMAT || colour->img.format == PACKED10_FORMAT || half || f32 || unorm16) &&
        make_buffer(VkDeviceSize{f32 ? 16u : half || unorm16 ? 8u : 4u} * colour->width * colour->height, VK_BUFFER_USAGE_TRANSFER_DST_BIT, d.colour)) {
        d.colour_width = colour->width, d.colour_height = colour->height, d.colour_half = half, d.colour_f32 = f32;
        d.colour_gamma16 = unorm16;
        d.colour_packed10 = colour->img.format == PACKED10_FORMAT;
        const VkAccessFlags ca = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        image_barrier(cb, colour->img.handle, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ca,
                      VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy r{};
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.imageExtent = {colour->width, colour->height, 1};
        vkCmdCopyImageToBuffer(cb, colour->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.colour.handle, 1, &r);
        image_barrier(cb, colour->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                      VK_ACCESS_TRANSFER_READ_BIT, ca, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    }
    slot.dumps.push_back(std::move(d));
}

// The dumps' files: d<draw>_depth.pgm (the depth from its least to its greatest value present, the
// range printed; d<draw>_depth.f32 its values), d<draw>_stencil.pgm (as stored), d<draw>_colour.ppm.
// XBOX360_TARGET_DUMP_RECT=x0,y0,x1,y1: every file cropped to that rectangle (to dump each of many draws).
void xenos_renderer::write_dumps(in_flight &slot) {
    const char *e = test_env("XBOX360_TARGET_DUMP");
    const std::string folder = e ? std::string(e, std::strcspn(e, ",")) : std::string(".");
    static const std::array<u32, 4> rect = [] {
        std::array<u32, 4> r{0, 0, ~0u, ~0u};
        if (const char *c = test_env("XBOX360_TARGET_DUMP_RECT"))
            for (u32 i = 0; i < 4 && *c; ++i) {
                char *end{};
                r[i] = static_cast<u32>(std::strtoul(c, &end, 10));
                c = *end == ',' ? end + 1 : end;
            }
        return r;
    }();
    // Rows [y0, y1) and columns [x0, x1) of a w x h image of `bpp` bytes a pixel; its size in cw, ch.
    const auto crop = [&](const u8 *px, u32 w, u32 h, size_t bpp, u32 &cw, u32 &ch) {
        const u32 x0 = std::min(rect[0], w), y0 = std::min(rect[1], h), x1 = std::clamp(rect[2], x0, w), y1 = std::clamp(rect[3], y0, h);
        cw = x1 - x0, ch = y1 - y0;
        std::vector<u8> out(size_t{cw} * ch * bpp);
        for (u32 y = 0; y < ch; ++y) std::memcpy(out.data() + size_t{y} * cw * bpp, px + (size_t{y0 + y} * w + x0) * bpp, size_t{cw} * bpp);
        return out;
    };
    const auto write_raw = [&](const std::string &name, const void *px, u32 w, u32 h, size_t bpp) {
        u32 cw, ch;
        const std::vector<u8> out = crop(static_cast<const u8 *>(px), w, h, bpp, cw, ch);
        if (FILE *f = std::fopen((folder + "/" + name).c_str(), "wb")) {
            std::fwrite(out.data(), 1, out.size(), f);
            std::fclose(f);
        }
    };
    for (auto &d : slot.dumps) {
        const auto write = [&](const std::string &name, const char *magic, u32 w, u32 h, const std::vector<u8> &px) {
            u32 cw, ch;
            const std::vector<u8> out = crop(px.data(), w, h, px.size() / (size_t{w} * h), cw, ch);
            if (FILE *f = std::fopen((folder + "/" + name).c_str(), "wb")) {
                std::fprintf(f, "%s\n%u %u\n255\n", magic, cw, ch);
                std::fwrite(out.data(), 1, out.size(), f);
                std::fclose(f);
            }
        };
        if (d.depth.handle) {
            vmaInvalidateAllocation(vk->allocator, d.depth.allocation, 0, VK_WHOLE_SIZE);
            vmaInvalidateAllocation(vk->allocator, d.stencil.allocation, 0, VK_WHOLE_SIZE);
            const size_t n = size_t{d.width} * d.height;
            const float *z = static_cast<const float *>(d.depth.mapped);
            const u8 *s = static_cast<const u8 *>(d.stencil.mapped);
            float lo = 1e30f, hi = -1e30f;
            u32 counts[256]{};
            for (size_t i = 0; i < n; ++i) lo = std::min(lo, z[i]), hi = std::max(hi, z[i]), ++counts[s[i]];
            std::vector<u8> zp(n), sp(s, s + n);
            for (size_t i = 0; i < n; ++i) zp[i] = hi > lo ? static_cast<u8>((z[i] - lo) / (hi - lo) * 255.0f + 0.5f) : 0;
            write("d" + std::to_string(d.draw) + "_depth.pgm", "P5", d.width, d.height, zp);
            write("d" + std::to_string(d.draw) + "_stencil.pgm", "P5", d.width, d.height, sp);
            // The depth's values themselves: d<draw>_depth.f32, 32-bit floats row by row (host order).
            write_raw("d" + std::to_string(d.draw) + "_depth.f32", z, d.width, d.height, sizeof(float));
            std::fprintf(stderr, "[xenos dump] draw %u depth %ux%u from %g to %g; stencil", d.draw, d.width, d.height, lo, hi);
            for (u32 v = 0, shown = 0; v < 256 && shown < 6; ++v)
                if (counts[v]) std::fprintf(stderr, " %u:%u", v, counts[v]), ++shown;
            std::fprintf(stderr, "\n");
            free_buffer(d.depth);
            free_buffer(d.stencil);
        }
        if (d.colour.handle) {
            vmaInvalidateAllocation(vk->allocator, d.colour.allocation, 0, VK_WHOLE_SIZE);
            const size_t n = size_t{d.colour_width} * d.colour_height;
            const u8 *p = static_cast<const u8 *>(d.colour.mapped);
            std::vector<u8> rgb(3 * n);
            if (d.colour_f32) {
                // Floats as 0-1 to 0-255 (clamped), and the values themselves: d<draw>_colour.f32, four
                // floats a pixel row by row.
                const float *v = static_cast<const float *>(d.colour.mapped);
                for (size_t i = 0; i < 3 * n; ++i) rgb[i] = static_cast<u8>(std::clamp(v[4 * (i / 3) + i % 3], 0.0f, 1.0f) * 255.0f + 0.5f);
                write_raw("d" + std::to_string(d.draw) + "_colour.f32", v, d.colour_width, d.colour_height, 16);
            } else if (d.colour_half) {
                // Halves as 0-1 to 0-255 (clamped; the HDR's brighter values white).
                const u16 *h = static_cast<const u16 *>(d.colour.mapped);
                const auto to_float = [](u16 v) {
                    const u32 sign = (v >> 15) & 1, e = (v >> 10) & 0x1f, m = v & 0x3ff;
                    const float f = e == 0 ? std::ldexp(static_cast<float>(m), -24) : e == 31 ? 65504.0f : std::ldexp(static_cast<float>(m | 0x400), static_cast<int>(e) - 25);
                    return sign ? -f : f;
                };
                for (size_t i = 0; i < 3 * n; ++i) rgb[i] = static_cast<u8>(std::clamp(to_float(h[4 * (i / 3) + i % 3]), 0.0f, 1.0f) * 255.0f + 0.5f);
                // The values themselves, the brighter ones too: d<draw>_colour.f16, four halves a pixel row by
                // row (host order; 7e3 and 16:16(:16:16) float targets are held so).
                write_raw("d" + std::to_string(d.draw) + "_colour.f16", h, d.colour_width, d.colour_height, 8);
            } else if (d.colour_gamma16) {
                // An 8:8:8:8 gamma target held linear (gamma_as_linear): its values as EDRAM's bytes would hold
                // them, the piecewise-linear encoding (xenos_pixel_head.glsl xenos_linear_to_gamma).
                const u16 *h = static_cast<const u16 *>(d.colour.mapped);
                const auto encode = [](u16 v) {
                    const float x = v / 65535.0f;
                    const float g = x < 0.0625f ? x * 1024.0f : x < 0.125f ? x * 512.0f + 32.0f : x < 0.5f ? x * 256.0f + 64.0f : x * 128.0f + 128.0f;
                    return static_cast<u8>(std::min(g, 255.0f) + 0.5f);
                };
                for (size_t i = 0; i < 3 * n; ++i) rgb[i] = encode(h[4 * (i / 3) + i % 3]);
            } else if (d.colour_packed10) {
                // 10:10:10:2 words: each 10-bit value's top 8 bits.
                const u32 *w = static_cast<const u32 *>(d.colour.mapped);
                for (size_t i = 0; i < n; ++i)
                    for (u32 k = 0; k < 3; ++k) rgb[3 * i + k] = static_cast<u8>((w[i] >> (10 * k + 2)) & 0xff);
            } else {
                for (size_t i = 0; i < n; ++i) rgb[3 * i] = p[4 * i], rgb[3 * i + 1] = p[4 * i + 1], rgb[3 * i + 2] = p[4 * i + 2];
                // Its fourth byte too (d<draw>_colour_4th.pgm).
                std::vector<u8> fourth(n);
                for (size_t i = 0; i < n; ++i) fourth[i] = p[4 * i + 3];
                write("d" + std::to_string(d.draw) + "_colour_4th.pgm", "P5", d.colour_width, d.colour_height, fourth);
            }
            write("d" + std::to_string(d.draw) + "_colour.ppm", "P6", d.colour_width, d.colour_height, rgb);
            free_buffer(d.colour);
        }
    }
    slot.dumps.clear();
}

namespace {
// A colour target's host bytes a pixel (its image's format); a depth target's depth aspect is 4.
u32 host_bytes(VkFormat format) {
    return format == VK_FORMAT_R32G32B32A32_SFLOAT ? 16
           : format == VK_FORMAT_R16G16B16A16_SFLOAT || format == VK_FORMAT_R16G16B16A16_UNORM || format == VK_FORMAT_R32G32_SFLOAT ? 8 : 4;
}
}

// A dump's seeds (edram_seeds): every target holding EDRAM's latest contents somewhere, read back
// once every batch before is done. A multisampled holder's tiles go first to a single-sampled twin
// over the same tiles (a 4x target of pitch P: one of pitch 2P and twice the rows; 2x: pitch P, twice
// the rows), copied sample for sample by edram_sync's draws, the twin holding them from then on (the
// running game's next draw into the holder copies them back, exactly).
bool xenos_renderer::snapshot_edram(const std::string &path, std::string &error) {
    submit_drain();
    complete(true);
    const auto kept_of = [](const target &t) {
        return t.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    };
    const auto access_of = [](const target &t) -> VkAccessFlags {
        return t.depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                       : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    };
    const auto stage_of = [](const target &t) -> VkPipelineStageFlags {
        return t.depth ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                       : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    };
    // (A tile owed a view's trip, edram_owed, goes into the seeds as its owner holds it: finer than EDRAM's words by what
    // the trip would have rounded off, so a replay may begin a step of the last bit from the run there.)
    std::vector<u64> multisampled;
    for (const u64 key : edram_owner)
        if (key && std::find(multisampled.begin(), multisampled.end(), key) == multisampled.end())
            if (const auto it = targets.find(key); it != targets.end() && it->second.msaa) multisampled.push_back(key);
    u32 twinned = 0, not_twinned = 0;
    if (!multisampled.empty()) {
        // The twins made first: making or growing one records and waits on a command buffer of its own.
        std::vector<std::pair<u64, u64>> twins;
        for (const u64 key : multisampled) {
            const target &u = targets.find(key)->second;
            if (!vk->sample_rate_shading || (!u.depth && (u.img.format == VK_FORMAT_R32_SFLOAT || u.img.format == VK_FORMAT_R32G32_SFLOAT))) {
                report_unmodelled("xenos renderer", "a dump's seeds: a multisampled target this host cannot copy sample by sample (left out: its tiles start as zeros in the replay)");
                ++not_twinned;
                continue;
            }
            const bool depth = u.depth;
            const u32 base = u.base, pitch = u.msaa == 2 ? 2 * u.pitch : u.pitch, format = u.format, rows = 2 * u.height, z = u.depth_format;
            target *twin = target_for(depth, base, pitch, 0, format, rows, error);
            if (!twin) return false;
            twin->depth_format = z;
            twins.emplace_back(key, twin->key);
        }
        in_flight &slot = slots[next_slot]; // free: every batch has retired
        vkResetDescriptorPool(device, slot.pool, 0);
        recording_pool = slot.pool;
        recording_made = &slot.made;
        const VkQueryPool timing = phase_pool;
        phase_pool = VK_NULL_HANDLE;
        VkCommandBuffer cb = vk->begin_oneshot();
        for (const auto &[from, to] : twins) {
            target &twin = targets.find(to)->second;
            const u32 tw = tile_width(0, wide_target(twin.depth, twin.format)), per_row = (twin.pitch + tw - 1) / tw;
            const auto held = [&](u32 ty, u32 tx) { return edram_owner[(twin.base + ty * per_row + tx) % EDRAM_TILES] == from; };
            for (u32 ty = 0; per_row && ty * 16 < twin.height; ++ty)
                for (u32 tx = 0; tx < per_row;) {
                    if (!held(ty, tx)) {
                        ++tx;
                        continue;
                    }
                    u32 end = tx + 1;
                    while (end < per_row && held(ty, end)) ++end;
                    edram_sync(cb, twin, static_cast<i32>(tx * tw), static_cast<i32>(ty * 16), static_cast<i32>(end * tw),
                               static_cast<i32>(ty * 16 + 16), [] {}, pixel_rect{});
                    tx = end;
                }
            ++twinned;
        }
        end_oneshot(cb);
        free_made(slot.made);
        vkResetDescriptorPool(device, slot.pool, 0);
        recording_pool = VK_NULL_HANDLE;
        recording_made = nullptr;
        phase_pool = timing;
    }
    // Each holder now single-sampled: its rows down to its last tile held, and each tile's holder.
    X::edram_seeds seeds;
    seeds.host_depth_format = static_cast<u32>(depth_format);
    std::vector<u64> keys;
    std::map<u64, u32> index;
    u32 held_tiles = 0;
    for (u32 k = 0; k < EDRAM_TILES; ++k) {
        const u64 key = edram_owner[k];
        const auto it = key ? targets.find(key) : targets.end();
        if (it == targets.end() || it->second.msaa) continue;
        const target &t = it->second;
        const u32 tw = tile_width(0, wide_target(t.depth, t.format)), per_row = (t.pitch + tw - 1) / tw;
        if (!per_row) continue;
        const auto [at, made] = index.try_emplace(key, static_cast<u32>(seeds.targets.size()));
        if (made) {
            X::edram_seeds::target s;
            s.depth = t.depth;
            s.base = t.base, s.pitch = t.pitch, s.format = t.format, s.depth_format = t.depth_format, s.width = t.width;
            s.bytes_per_pixel = t.depth ? 4 : host_bytes(t.img.format);
            seeds.targets.push_back(std::move(s));
            keys.push_back(key);
        }
        X::edram_seeds::target &s = seeds.targets[at->second];
        const u32 rel = (k + EDRAM_TILES - t.base % EDRAM_TILES) % EDRAM_TILES;
        s.rows = std::max(s.rows, std::min((rel / per_row + 1) * 16, t.height));
        seeds.owner[k] = at->second + 1;
        ++held_tiles;
    }
    struct read {
        buffer pixels, stencil;
    };
    std::vector<read> reads(keys.size());
    const auto free_reads = [&] {
        for (auto &r : reads) free_buffer(r.pixels), free_buffer(r.stencil);
    };
    VkCommandBuffer cb = vk->begin_oneshot();
    for (size_t n = 0; n < keys.size(); ++n) {
        const target &t = targets.find(keys[n])->second;
        const X::edram_seeds::target &s = seeds.targets[n];
        const VkDeviceSize count = VkDeviceSize{t.width} * s.rows;
        if (!make_buffer(count * s.bytes_per_pixel, VK_BUFFER_USAGE_TRANSFER_DST_BIT, reads[n].pixels) ||
            (t.depth && !make_buffer((count + 3) & ~VkDeviceSize{3}, VK_BUFFER_USAGE_TRANSFER_DST_BIT, reads[n].stencil))) {
            end_oneshot(cb);
            free_reads();
            error = "xenos renderer: no memory to read EDRAM's targets back";
            return false;
        }
        target_barrier(cb, t, kept_of(t), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, access_of(t), VK_ACCESS_TRANSFER_READ_BIT, stage_of(t),
                VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy r{};
        r.imageSubresource = {t.depth ? VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT} : VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT}, 0, 0, 1};
        r.imageExtent = {t.width, s.rows, 1};
        vkCmdCopyImageToBuffer(cb, t.img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, reads[n].pixels.handle, 1, &r);
        if (t.depth) {
            r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
            vkCmdCopyImageToBuffer(cb, t.img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, reads[n].stencil.handle, 1, &r);
        }
        target_barrier(cb, t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, kept_of(t), VK_ACCESS_TRANSFER_READ_BIT, access_of(t),
                VK_PIPELINE_STAGE_TRANSFER_BIT, stage_of(t));
    }
    end_oneshot(cb);
    size_t bytes = 0;
    for (size_t n = 0; n < keys.size(); ++n) {
        X::edram_seeds::target &s = seeds.targets[n];
        const size_t count = size_t{s.width} * s.rows;
        vmaInvalidateAllocation(vk->allocator, reads[n].pixels.allocation, 0, VK_WHOLE_SIZE);
        const u8 *p = static_cast<const u8 *>(reads[n].pixels.mapped);
        s.pixels.assign(p, p + count * s.bytes_per_pixel);
        if (s.depth) {
            vmaInvalidateAllocation(vk->allocator, reads[n].stencil.allocation, 0, VK_WHOLE_SIZE);
            const u8 *q = static_cast<const u8 *>(reads[n].stencil.mapped);
            s.stencil.assign(q, q + count);
        }
        bytes += s.pixels.size() + s.stencil.size();
    }
    free_reads();
    if (!seeds.save(path, error)) return false;
    std::fprintf(stderr, "[xenos seeds] %zu targets hold %u of EDRAM's tiles (%u multisampled ones copied into single-sampled twins, %u left out): "
                         "%.1f MB to %s\n",
                 seeds.targets.size(), held_tiles, twinned, not_twinned, static_cast<double>(bytes) / 1048576.0, path.c_str());
    return true;
}

// A replay's EDRAM from a dump's seeds: each target made and filled, each tile's holder set, and
// nothing counted synced (each target brings its tiles in from their holders when next used).
bool xenos_renderer::seed_edram(const X::edram_seeds &seeds, std::string &error) {
    submit_drain();
    complete(true);
    std::vector<u64> keys(seeds.targets.size());
    u32 left_out = 0;
    for (size_t n = 0; n < seeds.targets.size(); ++n) {
        const X::edram_seeds::target &s = seeds.targets[n];
        const size_t count = size_t{s.width} * s.rows;
        // An 8:8:8:8 gamma target's seed as its bytes (a dump from before gamma_as_linear, or from a host
        // without it) into its 8:8:8:8 alias: the gamma target takes them from there, decoded (edram_sync).
        const u32 format = !s.depth && s.format == 1 && s.bytes_per_pixel == 4 ? 0 : s.format;
        // (A 2:10:10:10 unsigned normalised target's seeds from before its host format was 10:10:10:2:
        // half floats, packed as they are put in.)
        const bool fits = s.rows && s.width == s.pitch && s.pixels.size() == count * s.bytes_per_pixel &&
                          (s.depth ? seeds.host_depth_format == static_cast<u32>(depth_format) && s.stencil.size() == count
                                   : host_bytes(color_format(format)) == s.bytes_per_pixel || (format == 2 && s.bytes_per_pixel == 8));
        if (!fits) {
            report_unmodelled("xenos renderer", "a dump's seed target this host cannot take (another depth format or pixel size): left out, its tiles zeros");
            ++left_out;
            continue;
        }
        target *t = target_for(s.depth, s.base, s.pitch, 0, format, s.rows, error);
        if (!t) return false;
        t->depth_format = s.depth_format;
        keys[n] = t->key;
    }
    std::vector<buffer> staging;
    const auto free_staging = [&] {
        for (auto &b : staging) free_buffer(b);
    };
    const auto upload = [&](const std::vector<u8> &bytes) -> VkBuffer {
        buffer b;
        if (!make_buffer(std::max<size_t>(bytes.size(), 4), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, b)) return VK_NULL_HANDLE;
        std::memcpy(b.mapped, bytes.data(), bytes.size());
        vmaFlushAllocation(vk->allocator, b.allocation, 0, VK_WHOLE_SIZE);
        staging.push_back(b);
        return b.handle;
    };
    VkCommandBuffer cb = vk->begin_oneshot();
    for (size_t n = 0; n < keys.size(); ++n) {
        if (!keys[n]) continue;
        const X::edram_seeds::target &s = seeds.targets[n];
        const target &t = targets.find(keys[n])->second;
        std::vector<u8> packed;
        if (!s.depth && t.img.format == PACKED10_FORMAT && s.bytes_per_pixel == 8) {
            packed.resize(s.pixels.size() / 2);
            const auto unorm = [](u16 h, float steps) {
                const float v = half_to_float(h);
                return static_cast<u32>(std::nearbyint(std::clamp(std::isnan(v) ? 0.0f : v, 0.0f, 1.0f) * steps));
            };
            for (size_t i = 0; i < packed.size() / 4; ++i) {
                u16 h[4];
                std::memcpy(h, s.pixels.data() + 8 * i, 8);
                const u32 word = unorm(h[0], 1023.0f) | unorm(h[1], 1023.0f) << 10 | unorm(h[2], 1023.0f) << 20 | unorm(h[3], 3.0f) << 30;
                std::memcpy(packed.data() + 4 * i, &word, 4);
            }
        }
        const VkBuffer pixels = upload(packed.empty() ? s.pixels : packed), stencil = s.depth ? upload(s.stencil) : VK_NULL_HANDLE;
        if (!pixels || (s.depth && !stencil)) {
            end_oneshot(cb);
            free_staging();
            error = "xenos renderer: no memory to seed EDRAM's targets";
            return false;
        }
        const VkImageLayout kept = t.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        const VkAccessFlags kept_access = t.depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                                                  : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        const VkPipelineStageFlags kept_stage = t.depth ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                                                        : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        target_barrier(cb, t, kept, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kept_access, VK_ACCESS_TRANSFER_WRITE_BIT, kept_stage,
                VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy r{};
        r.imageSubresource = {t.depth ? VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT} : VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT}, 0, 0, 1};
        r.imageExtent = {s.width, s.rows, 1};
        vkCmdCopyBufferToImage(cb, pixels, t.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        if (t.depth) {
            r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
            vkCmdCopyBufferToImage(cb, stencil, t.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        }
        target_barrier(cb, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kept, VK_ACCESS_TRANSFER_WRITE_BIT, kept_access,
                VK_PIPELINE_STAGE_TRANSFER_BIT, kept_stage);
    }
    end_oneshot(cb);
    free_staging();
    u32 held = 0;
    for (u32 k = 0; k < EDRAM_TILES; ++k) {
        const u32 o = seeds.owner[k];
        edram_owner[k] = o && o <= keys.size() ? keys[o - 1] : 0;
        held += edram_owner[k] != 0;
    }
    edram_owed.fill(0);
    edram_owed_tiles = 0;
    owed_rects.clear();
    ++edram_generation;
    for (auto &[key, t] : targets) t.synced_at = 0;
    std::fprintf(stderr, "[xenos seeds] EDRAM seeded: %zu targets hold %u tiles (%u left out)\n", seeds.targets.size() - left_out, held, left_out);
    return true;
}

void xenos_renderer::retire(in_flight &slot) {
    // Its fence (waited for if it has not passed), then its resolves into their destinations'
    // layout (tiled, the rectangle at its own place: Xenia's rule) and into RAM, then what it made.
    render_jitter();
    static const long memory_every = test_env("XBOX360_RENDER_MEMORY") ? std::max(1l, std::atol(test_env("XBOX360_RENDER_MEMORY"))) : 0;
    const auto t0 = job_times::clock::now();
    if (memory_every && t0 - memory_said >= std::chrono::seconds(memory_every)) memory_said = t0, say_memory("now");
    await_submitted(slot.handed, UINT64_MAX);
    wait_fence(slot.fence);
    fences->let_go(slot.fence);
    vkResetFences(device, 1, &slot.fence);
    if (!slot.dumps.empty()) write_dumps(slot);
    if (!slot.zpd.empty()) settle_samples(slot);
    const auto t1 = job_times::clock::now();
    if (const u64 waited = ns_between(t0, t1); waited >= 1'000'000) {
        ++job_now.fences, job_now.fence_ns += waited;
        if (slot.interp_cost) job_now.fence_cost += slot.interp_cost, job_now.fence_parts += slot.parts;
    }
    for (auto &r : slot.readbacks) {
        // Where the GPU encoded the destination (encode_resolve), the rectangle's bytes are copied
        // into RAM from that; XBOX360_VERIFY_ENCODE=1 also converts the pixels here as before, into
        // a copy, and compares the two.
        if (r.kept) {
            // Kept on the GPU: its copy is its range's bytes until release_kept.
            free_buffer(r.data);
            free_buffer(r.stencil);
            free_buffer(r.encoded);
            continue;
        }
        if (r.exported) {
            // A memory export's destination: its copy into RAM as it is, or compared with RAM's
            // bytes (the CPU's exports, XBOX360_EXPORT_VERIFY).
            vmaInvalidateAllocation(vk->allocator, r.data.allocation, 0, VK_WHOLE_SIZE);
            const auto *copy = static_cast<const u8 *>(r.data.mapped);
            if (!memory || !memory->ram || u64{r.address} + r.extent > memory->ram_size) {
                if (deferred_error.empty()) deferred_error = "xenos renderer: a memory export's store is outside RAM";
            } else if (r.export_verify) {
                u64 differ = 0;
                u32 first = ~0u;
                const u8 *expected = r.export_expected.size() >= r.extent ? r.export_expected.data() : memory->ram + r.address;
                for (u32 i = 0; i < r.extent; ++i)
                    if (copy[i] != expected[i]) {
                        if (first == ~0u) first = i;
                        ++differ;
                    }
                ++export_checks[0];
                if (differ) {
                    ++export_checks[1];
                    export_checks[2] += differ;
                    // Each shader's first few (a count of each at the end).
                    static std::unordered_map<u64, u32> told;
                    if (++told[r.export_vs] <= 3) {
                        const u32 at = first & ~15u;
                        std::fprintf(stderr, "[xenos renderer] XBOX360_EXPORT_VERIFY: export %llu (vs %016llx) into %08x (%u bytes): %llu bytes differ, the first at +%u; "
                                             "the GPU's / the CPU's from +%u:",
                                     static_cast<unsigned long long>(r.serial), static_cast<unsigned long long>(r.export_vs), r.address, r.extent,
                                     static_cast<unsigned long long>(differ), first, at);
                        for (u32 i = at; i < std::min(at + 16, r.extent); ++i) std::fprintf(stderr, " %02x/%02x", copy[i], expected[i]);
                        std::fprintf(stderr, "\n");
                    }
                }
            } else {
                // The bytes it changed, eight at a time where none did.
                u8 *ram = memory->ram + r.address;
                for (const auto &s : r.export_starts)
                    if (s.from && u64{s.to} + s.bytes <= r.export_base.size()) std::memcpy(r.export_base.data() + s.to, s.from, s.bytes);
                const u8 *base = r.export_base.data();
                const u32 known = static_cast<u32>(std::min<size_t>(r.export_base.size(), r.extent));
                u32 i = 0;
                for (; i + 8 <= known; i += 8) {
                    u64 a, b;
                    std::memcpy(&a, copy + i, 8);
                    std::memcpy(&b, base + i, 8);
                    if (a == b) continue;
                    for (u32 k = 0; k < 8; ++k)
                        if (copy[i + k] != base[i + k]) ram[i + k] = copy[i + k];
                }
                for (; i < known; ++i)
                    if (copy[i] != base[i]) ram[i] = copy[i];
                if (known < r.extent) std::memcpy(ram + known, copy + known, r.extent - known);
                // The emulator's own stores: the RAM write log noted, as the CPU's export is (a texture
                // or kept vertex buffer read from here after is hashed again).
                jsm::g_ram_write_log.note(ram, r.extent);
            }
            if (r.export_verify) free_buffer(r.data); // (else export_outputs')
            continue;
        }
        const bool encoded = r.encoded.handle != VK_NULL_HANDLE;
        const bool in_ram = memory && memory->ram && u64{r.address} + size_t{r.extent} <= memory->ram_size;
        if (encoded && !verify_encode) {
            if (in_ram) X::check_renderer_store(r.address, r.address + r.extent, r.recorded, "a read-back resolve's store");
            if (in_ram && r.ram_then.size() == r.extent) {
                // XBOX360_STORE_CHECK: the bytes this store changes that are not as they were when the resolve was
                // recorded: written since, by the CPU, or by another resolve's store into the same place.
                const u8 *ram = memory->ram + r.address;
                const std::vector<u8> before(ram, ram + r.extent);
                store_encoded(r, memory->ram + r.address, nullptr);
                u32 newer = 0, first = 0;
                for (u32 i = 0; i < r.extent; ++i)
                    if (ram[i] != before[i] && before[i] != r.ram_then[i] && !newer++) first = i;
                static u64 stores = 0, over = 0;
                over += newer != 0;
                if (newer && over <= 400)
                    std::fprintf(stderr, "[xenos store check] a read-back resolve's store into %08x+%x overwrites %u bytes written since it was recorded (first %08x)\n",
                                 r.address, r.extent, newer, r.address + first);
                if (++stores % 2000 == 0)
                    std::fprintf(stderr, "[xenos store check] read-back resolves' stores %llu, %llu over bytes written since\n",
                                 static_cast<unsigned long long>(stores), static_cast<unsigned long long>(over));
            } else if (in_ram) store_encoded(r, memory->ram + r.address, nullptr);
            else if (deferred_error.empty()) deferred_error = "xenos renderer: a resolve's store is outside RAM";
            free_buffer(r.data);
            free_buffer(r.stencil);
            free_buffer(r.encoded);
            continue;
        }
        std::vector<u8> check(encoded ? size_t{r.extent} : 0);
        u8 *const out = encoded ? check.data() : in_ram ? memory->ram + r.address : nullptr;
        vmaInvalidateAllocation(vk->allocator, r.data.allocation, 0, VK_WHOLE_SIZE);
        const bool swap_red_blue = (r.info >> 24) & 1;
        const auto *pixels = static_cast<const u32 *>(r.data.mapped);
        // A depth resolve's words: depth in bits 8-31 (24-bit unsigned normalised, or 20e4 for
        // D24FS8), stencil in 0-7, from the host's depth (32-bit float, or 24-bit normalised in the
        // low bits) and stencil bytes.
        std::vector<u32> depth_words;
        if (r.depth) {
            vmaInvalidateAllocation(vk->allocator, r.stencil.allocation, 0, VK_WHOLE_SIZE);
            const auto *stencil = static_cast<const u8 *>(r.stencil.mapped);
            const bool host_float = depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT;
            depth_words.resize(size_t{r.rect_w} * r.rect_h);
            for (size_t i = 0; i < depth_words.size(); ++i) {
                const float d = host_float ? std::clamp(std::bit_cast<float>(pixels[i]), 0.0f, 1.0f)
                                           : static_cast<float>(pixels[i] & 0xffffff) / 16777215.0f;
                const u32 d24 = r.float_depth ? float_to_20e4(d)
                                              : host_float ? static_cast<u32>(std::nearbyint(d * 16777215.0f)) : pixels[i] & 0xffffff;
                depth_words[i] = d24 << 8 | stencil[i];
            }
            pixels = depth_words.data();
            free_buffer(r.stencil);
        }
        if (r.traced && !r.wide && !r.pair32) dump_resolve(r, pixels);
        if (!in_ram) {
            if (deferred_error.empty()) deferred_error = "xenos renderer: a resolve's store is outside RAM";
        } else if (r.pair32) {
            // A 32:32 float target's two floats a pixel into 32:32 float (two words, 8-byte texels),
            // 32-bit float (red, 4-byte texels) or 16:16 float (red the low half of one word), each
            // word swapped by the endian mode, at the pixel's tiled place.
            const auto *words = static_cast<const u32 *>(r.data.mapped);
            const u32 format = (r.info >> 7) & 0x3f, mode = r.info & 3;
            const auto swapped = [&](u32 v) {
                switch (mode) {
                    case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
                    case 2: return std::byteswap(v);
                    case 3: return (v << 16) | (v >> 16);
                    default: return v;
                }
            };
            const u32 log2b = format == 37 ? 3 : 2;
            for (u32 y = 0; y < r.rect_h; ++y)
                for (u32 x = 0; x < r.rect_w; ++x) {
                    const size_t i = size_t{y} * r.rect_w + x;
                    const size_t at = size_t{X::tiled_offset_2d(r.rect_x + x, r.rect_y + y, r.pitch, log2b)} << log2b;
                    if (at + (size_t{1} << log2b) > size_t{r.extent}) continue;
                    if (format == 37) {
                        const u32 pair[2] = {swapped(words[2 * i]), swapped(words[2 * i + 1])};
                        std::memcpy(out + at, pair, 8);
                    } else {
                        const u32 word = format == 36 ? words[2 * i]
                                                      : float_to_half(std::bit_cast<float>(words[2 * i])) |
                                                            float_to_half(std::bit_cast<float>(words[2 * i + 1])) << 16;
                        const u32 w = swapped(word);
                        std::memcpy(out + at, &w, 4);
                    }
                }
            if (!encoded) jsm::g_ram_write_log.note(memory->ram + r.address, size_t{r.extent});
        } else if (r.wide) {
            // A half-float target's four halves a pixel (a 2:10:10:10 unsigned normalised target's
            // 10:10:10:2 word), each value times 2^bias, into 16:16:16:16 (unsigned or signed
            // normalised) or its float: x and y in the first 32-bit word (x the low half), z and w the
            // second, each word swapped by the endian mode, at the pixel's tiled place for 8-byte
            // texels; or into 2:10:10:10.
            const auto *halves = static_cast<const u16 *>(r.data.mapped);
            const auto *words = static_cast<const u32 *>(r.data.mapped);
            const auto *floats = static_cast<const float *>(r.data.mapped);
            const u32 format = (r.info >> 7) & 0x3f, number = (r.info >> 13) & 7, mode = r.info & 3;
            const float scale = std::ldexp(1.0f, static_cast<i32>(r.info << 10) >> 26);
            // Component k of pixel i, times 2^bias.
            // Red and blue exchanged where the resolve asks (RB_COPY_DEST_INFO bit 24).
            const bool swap_rb = (r.info >> 24) & 1;
            const auto value = [&](size_t i, u32 k) -> float {
                if (swap_rb && k != 1 && k != 3) k ^= 2;
                if (r.float32) return floats[4 * i + k] * scale;
                if (!r.packed10) return half_to_float(halves[4 * i + k]) * scale;
                const u32 w = words[i];
                return (k == 3 ? static_cast<float>(w >> 30) / 3.0f : static_cast<float>((w >> (10 * k)) & 0x3ff) / 1023.0f) * scale;
            };
            if (r.traced) {
                if (!r.packed10 && !r.float32) dump_wide_resolve(r, halves, scale);
                else {
                    std::vector<u16> as_halves(size_t{r.rect_w} * r.rect_h * 4);
                    for (size_t i = 0; i < as_halves.size() / 4; ++i)
                        for (u32 k = 0; k < 4; ++k) as_halves[4 * i + k] = static_cast<u16>(float_to_half(value(i, k) / scale));
                    dump_wide_resolve(r, as_halves.data(), scale);
                }
            }
            const auto component = [&](float v) -> u32 {
                if (format == 32 || format == 31 || format == 30) return float_to_half(v);
                // As integers (number 2 unsigned, 3 signed): each value rounded and clamped.
                if (number == 2) return static_cast<u32>(std::nearbyint(std::clamp(std::isnan(v) ? 0.0f : v, 0.0f, 65535.0f)));
                if (number == 3) return static_cast<u16>(static_cast<i16>(std::nearbyint(std::clamp(std::isnan(v) ? 0.0f : v, -32768.0f, 32767.0f))));
                if (number == 1) return static_cast<u16>(static_cast<i16>(std::nearbyint(std::clamp(std::isnan(v) ? 0.0f : v, -1.0f, 1.0f) * 32767.0f)));
                return static_cast<u32>(std::nearbyint(std::clamp(std::isnan(v) ? 0.0f : v, 0.0f, 1.0f) * 65535.0f));
            };
            const auto swapped = [&](u32 v) {
                switch (mode) {
                    case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
                    case 2: return std::byteswap(v);
                    case 3: return (v << 16) | (v >> 16);
                    default: return v;
                }
            };
            u8 *const base = out;
            if (format == 6 || format == 16 || format == 17) {
                // 8:8:8:8, 10:11:11 or 11:11:10 unsigned normalised: one word a texel, x from bit 0 up
                // (10:11:11 x and y 11 bits, z 10; 11:11:10 x 10, y and z 11).
                const auto unorm = [&](float v, float steps) {
                    return static_cast<u32>(std::nearbyint(std::clamp(std::isnan(v) ? 0.0f : v, 0.0f, 1.0f) * steps));
                };
                for (u32 y = 0; y < r.rect_h; ++y)
                    for (u32 x = 0; x < r.rect_w; ++x) {
                        const size_t i = size_t{y} * r.rect_w + x;
                        const size_t at = 4 * size_t{X::tiled_offset_2d(r.rect_x + x, r.rect_y + y, r.pitch, 2)};
                        if (at + 4 > size_t{r.extent}) continue;
                        const u32 word = format == 6 ? unorm(value(i, 0), 255.0f) | unorm(value(i, 1), 255.0f) << 8 |
                                                           unorm(value(i, 2), 255.0f) << 16 | unorm(value(i, 3), 255.0f) << 24
                                       : format == 16 ? unorm(value(i, 0), 2047.0f) | unorm(value(i, 1), 2047.0f) << 11 | unorm(value(i, 2), 1023.0f) << 22
                                                      : unorm(value(i, 0), 1023.0f) | unorm(value(i, 1), 2047.0f) << 10 | unorm(value(i, 2), 2047.0f) << 21;
                        const u32 out_word = swapped(word);
                        std::memcpy(base + at, &out_word, 4);
                    }
            } else if (format == 30 || format == 24) {
                // 16-bit float or 16 (normalised), red alone: its value at the texel's two bytes within its swapped word
                // (as a 32-bit float target's, below).
                for (u32 y = 0; y < r.rect_h; ++y)
                    for (u32 x = 0; x < r.rect_w; ++x) {
                        const size_t i = size_t{y} * r.rect_w + x;
                        const size_t at = 2 * size_t{X::tiled_offset_2d(r.rect_x + x, r.rect_y + y, r.pitch, 1)};
                        if ((at & ~size_t{3}) + 4 > size_t{r.extent}) continue;
                        const u32 shift = 8 * static_cast<u32>(at & 2), half = component(value(i, 0));
                        u32 word;
                        std::memcpy(&word, base + (at & ~size_t{3}), 4);
                        word = (word & ~swapped(0xffffu << shift)) | swapped(half << shift);
                        std::memcpy(base + (at & ~size_t{3}), &word, 4);
                    }
            } else if (format == 25 || format == 31) {
                // 16:16 (normalised) or its float: x the low half of one 32-bit word a texel.
                for (u32 y = 0; y < r.rect_h; ++y)
                    for (u32 x = 0; x < r.rect_w; ++x) {
                        const size_t i = size_t{y} * r.rect_w + x;
                        const size_t at = 4 * size_t{X::tiled_offset_2d(r.rect_x + x, r.rect_y + y, r.pitch, 2)};
                        if (at + 4 > size_t{r.extent}) continue;
                        const u32 word = swapped(component(value(i, 0)) | component(value(i, 1)) << 16);
                        std::memcpy(base + at, &word, 4);
                    }
            } else if (format == 7) {
                // 2:10:10:10, unsigned normalised: red bits 0-9, green 10-19, blue 20-29, alpha 30-31;
                // one 32-bit word a pixel at its tiled place (a 10:10:10:2 target's own word where no
                // bias scales it).
                const auto unorm = [&](float v, float steps) {
                    return static_cast<u32>(std::nearbyint(std::clamp(std::isnan(v) ? 0.0f : v, 0.0f, 1.0f) * steps));
                };
                const bool as_is = r.packed10 && scale == 1.0f && !swap_rb;
                for (u32 y = 0; y < r.rect_h; ++y)
                    for (u32 x = 0; x < r.rect_w; ++x) {
                        const size_t i = size_t{y} * r.rect_w + x;
                        const size_t at = 4 * size_t{X::tiled_offset_2d(r.rect_x + x, r.rect_y + y, r.pitch, 2)};
                        if (at + 4 > size_t{r.extent}) continue;
                        const u32 word = swapped(as_is ? words[i]
                                                       : unorm(value(i, 0), 1023.0f) | unorm(value(i, 1), 1023.0f) << 10 | unorm(value(i, 2), 1023.0f) << 20 |
                                                             unorm(value(i, 3), 3.0f) << 30);
                        std::memcpy(base + at, &word, 4);
                    }
            } else
            for (u32 y = 0; y < r.rect_h; ++y)
                for (u32 x = 0; x < r.rect_w; ++x) {
                    const size_t i = size_t{y} * r.rect_w + x;
                    const size_t at = 8 * size_t{X::tiled_offset_2d(r.rect_x + x, r.rect_y + y, r.pitch, 3)};
                    if (at + 8 > size_t{r.extent}) continue;
                    const u32 pair[2] = {swapped(component(value(i, 0)) | component(value(i, 1)) << 16), swapped(component(value(i, 2)) | component(value(i, 3)) << 16)};
                    std::memcpy(base + at, pair, 8);
                }
            if (!encoded) jsm::g_ram_write_log.note(memory->ram + r.address, size_t{r.extent});
        } else if (((r.info >> 7) & 0x3f) == 2) {
            // An 8:8:8:8 target into 8: its red byte (red after any red-blue swap) at the texel's
            // tiled place within its word as the endian mode swaps that word (xenos_resolve.comp's
            // kind 13).
            const u32 mode = r.info & 3;
            const auto swap = [&](u32 v) {
                switch (mode) {
                    case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
                    case 2: return std::byteswap(v);
                    case 3: return (v << 16) | (v >> 16);
                    default: return v;
                }
            };
            for (u32 y = 0; y < r.rect_h; ++y)
                for (u32 x = 0; x < r.rect_w; ++x) {
                    const size_t at = size_t{X::tiled_offset_2d(r.rect_x + x, r.rect_y + y, r.pitch, 0)};
                    if ((at & ~size_t{3}) + 4 > size_t{r.extent}) continue;
                    const u32 v = pixels[size_t{y} * r.rect_w + x], red = swap_red_blue ? (v >> 16) & 0xff : v & 0xff;
                    const u32 shift = 8 * static_cast<u32>(at & 3);
                    u32 word;
                    std::memcpy(&word, out + (at & ~size_t{3}), 4);
                    word = (word & ~swap(0xffu << shift)) | swap(red << shift);
                    std::memcpy(out + (at & ~size_t{3}), &word, 4);
                }
            if (!encoded) jsm::g_ram_write_log.note(memory->ram + r.address, size_t{r.extent});
        } else if (((r.info >> 7) & 0x3f) == 7) {
            // An 8:8:8:8 target into 2:10:10:10, unsigned normalised: red, green and blue widened to 10
            // bits and alpha narrowed to 2 (c times its largest value / 255, to nearest), red and blue
            // swapped first where the resolve asks; one word a texel at its tiled place, swapped by the
            // endian mode (xenos_resolve.comp's kind 12, format 7).
            const u32 mode = r.info & 3;
            const auto swap = [&](u32 v) {
                switch (mode) {
                    case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
                    case 2: return std::byteswap(v);
                    case 3: return (v << 16) | (v >> 16);
                    default: return v;
                }
            };
            const auto bits = [](u32 c, u32 n) { return (c * ((1u << n) - 1) + 127) / 255; };
            for (u32 y = 0; y < r.rect_h; ++y)
                for (u32 x = 0; x < r.rect_w; ++x) {
                    const size_t at = 4 * size_t{X::tiled_offset_2d(r.rect_x + x, r.rect_y + y, r.pitch, 2)};
                    if (at + 4 > size_t{r.extent}) continue;
                    u32 v = pixels[size_t{y} * r.rect_w + x];
                    if (swap_red_blue) v = (v & 0xff00ff00u) | ((v & 0xffu) << 16) | ((v >> 16) & 0xffu);
                    const u32 word = swap(bits(v & 0xff, 10) | bits((v >> 8) & 0xff, 10) << 10 | bits((v >> 16) & 0xff, 10) << 20 | bits(v >> 24, 2) << 30);
                    std::memcpy(out + at, &word, 4);
                }
            if (!encoded) jsm::g_ram_write_log.note(memory->ram + r.address, size_t{r.extent});
        } else if (const u32 df = (r.info >> 7) & 0x3f; df == 3 || df == 4 || df == 5 || df == 10 || df == 15) {
            // An 8:8:8:8 target into a 16-bit packed format: each component rounded to its bits
            // (c times its largest value / 255, to nearest), red and blue swapped first where the
            // resolve asks, the 16 bits at the texel's tiled place within its word as the endian
            // mode swaps that word (xenos_resolve.comp's kind 12; the layouts the decode reads).
            const u32 mode = r.info & 3;
            const auto swap = [&](u32 v) {
                switch (mode) {
                    case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
                    case 2: return std::byteswap(v);
                    case 3: return (v << 16) | (v >> 16);
                    default: return v;
                }
            };
            const auto bits = [](u32 c, u32 n) { return (c * ((1u << n) - 1) + 127) / 255; };
            for (u32 y = 0; y < r.rect_h; ++y)
                for (u32 x = 0; x < r.rect_w; ++x) {
                    const size_t at = 2 * size_t{X::tiled_offset_2d(r.rect_x + x, r.rect_y + y, r.pitch, 1)};
                    if ((at & ~size_t{3}) + 4 > size_t{r.extent}) continue;
                    u32 v = pixels[size_t{y} * r.rect_w + x];
                    if (swap_red_blue) v = (v & 0xff00ff00u) | ((v & 0xffu) << 16) | ((v >> 16) & 0xffu);
                    const u32 cr = v & 0xff, cg = (v >> 8) & 0xff, cb = (v >> 16) & 0xff, ca = v >> 24;
                    const u32 h = df == 15 ? bits(cr, 4) | bits(cg, 4) << 4 | bits(cb, 4) << 8 | bits(ca, 4) << 12
                                : df == 3  ? bits(cr, 5) | bits(cg, 5) << 5 | bits(cb, 5) << 10 | bits(ca, 1) << 15
                                : df == 4  ? bits(cr, 5) | bits(cg, 6) << 5 | bits(cb, 5) << 11
                                : df == 5  ? bits(cr, 5) | bits(cg, 5) << 5 | bits(cb, 6) << 10
                                           : cr | cg << 8;
                    const u32 shift = 8 * static_cast<u32>(at & 2);
                    u32 word;
                    std::memcpy(&word, out + (at & ~size_t{3}), 4);
                    word = (word & ~swap(0xffffu << shift)) | swap(h << shift);
                    std::memcpy(out + (at & ~size_t{3}), &word, 4);
                }
            if (!encoded) jsm::g_ram_write_log.note(memory->ram + r.address, size_t{r.extent});
        } else if (((r.info >> 7) & 0x3f) == 30) {
            // A 32-bit float target into 16-bit float: each pixel's half at its tiled place (two bytes),
            // within its 32-bit word as the endian mode swaps that word (the decode reads it back so:
            // the word swapped, the half at the texel's byte offset within it).
            const u32 mode = r.info & 3;
            const auto swap = [&](u32 v) {
                switch (mode) {
                    case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
                    case 2: return std::byteswap(v);
                    case 3: return (v << 16) | (v >> 16);
                    default: return v;
                }
            };
            for (u32 y = 0; y < r.rect_h; ++y)
                for (u32 x = 0; x < r.rect_w; ++x) {
                    const size_t at = 2 * size_t{X::tiled_offset_2d(r.rect_x + x, r.rect_y + y, r.pitch, 1)};
                    if ((at & ~size_t{3}) + 4 > size_t{r.extent}) continue;
                    const u32 shift = 8 * static_cast<u32>(at & 2), half = float_to_half(std::bit_cast<float>(pixels[size_t{y} * r.rect_w + x]));
                    u32 word;
                    std::memcpy(&word, out + (at & ~size_t{3}), 4);
                    word = (word & ~swap(0xffffu << shift)) | swap(half << shift);
                    std::memcpy(out + (at & ~size_t{3}), &word, 4);
                }
            if (!encoded) jsm::g_ram_write_log.note(memory->ram + r.address, size_t{r.extent});
        } else {
            // The rectangle's pixels straight into RAM at their tiled places; the destination's
            // other bytes are left as RAM has them.
            // Four 32-bit texels whose x is aligned to 4 lie together in the layout (bits 2-3 of
            // the offset are x's low two bits: xenos_tiling.h), so each such run takes one offset.
            // The swaps chosen once, outside the loop.
            u8 *const base = out;
            const size_t limit = size_t{r.extent};
            // Into a 3D texture's slice (RB_COPY_DEST_INFO bit 3, the slice in its group of four in
            // bits 4-5: xenos_draw.cpp): the 3D layout from the group's base.
            const bool slice3d = (r.info & 8) != 0;
            const u32 z3 = (r.info >> 4) & 7; // the slice in its eight; its group's 16 KB before the base
            const auto store = [&](auto convert) {
                for (u32 y = 0; y < r.rect_h; ++y) {
                    const u32 gy = r.rect_y + y;
                    const u32 *row = pixels + size_t{y} * r.rect_w;
                    for (u32 x = 0; x < r.rect_w;) {
                        const u32 gx = r.rect_x + x;
                        const u32 run = std::min<u32>(4 - (gx & 3), r.rect_w - x);
                        const size_t at = 4 * size_t{slice3d ? X::tiled_offset_3d_32(gx, gy, z3) - (z3 >> 2) * 4096 : X::tiled_offset_2d(gx, gy, r.pitch, 2)};
                        if (at + 4 * size_t{run} <= limit) {
                            u32 words[4];
                            for (u32 k = 0; k < run; ++k) words[k] = convert(row[x + k]);
                            std::memcpy(base + at, words, 4 * size_t{run});
                        }
                        x += run;
                    }
                }
            };
            const u32 mode = r.info & 3;
            const auto by_mode = [&](auto pre) {
                switch (mode) {
                    case 1: store([&](u32 v) { v = pre(v); return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu); }); break;
                    case 2: store([&](u32 v) { return std::byteswap(pre(v)); }); break;
                    case 3: store([&](u32 v) { v = pre(v); return (v << 16) | (v >> 16); }); break;
                    default: store([&](u32 v) { return pre(v); }); break;
                }
            };
            if (swap_red_blue) by_mode([](u32 v) { return (v & 0xff00ff00u) | ((v & 0xffu) << 16) | ((v >> 16) & 0xffu); });
            else by_mode([](u32 v) { return v; });
            // A store from this host thread, which the layer's protection does not see: noted.
            if (!encoded) jsm::g_ram_write_log.note(memory->ram + r.address, size_t{r.extent});
        }
        if (encoded) {
            if (in_ram) {
                const u32 differ = store_encoded(r, memory->ram + r.address, check.data());
                ++encode_checks[0];
                if (differ) {
                    ++encode_checks[1];
                    std::fprintf(stderr, "[xenos renderer] VERIFY_ENCODE: resolve %llu into %08x (%ux%u at %u,%u, info %08x%s%s): %u texels differ\n",
                                 static_cast<unsigned long long>(r.serial), r.address, r.rect_w, r.rect_h, r.rect_x, r.rect_y, r.info,
                                 r.depth ? ", depth" : "", r.wide ? ", 64-bit" : "", differ);
                }
                if (encode_checks[0] % 500 == 0)
                    std::fprintf(stderr, "[xenos renderer] VERIFY_ENCODE: %llu resolves checked, %llu differed\n",
                                 static_cast<unsigned long long>(encode_checks[0]), static_cast<unsigned long long>(encode_checks[1]));
            }
            free_buffer(r.encoded);
        }
        free_buffer(r.data);
    }
    // The command processor may read these destinations from RAM again (and stop counting them
    // pending) once it sees their numbers.
    u64 newest = 0;
    for (const auto &r : slot.readbacks) newest = std::max(newest, r.serial);
    if (newest && retired_out && newest > retired_out->load(std::memory_order_relaxed)) retired_out->store(newest, std::memory_order_release);
    slot.readbacks.clear();
    if (slot.queries && !slot.phases.empty()) {
        // XBOX360_RENDER_TIMES=5: the batch's intervals by kind (stamp 1 after the uploads, the
        // phases' from 2, the batch's end after them).
        const size_t k = slot.phases.size();
        std::vector<u64> ts(k + 2);
        vkGetQueryPoolResults(device, slot.queries, 0, static_cast<u32>(ts.size()), ts.size() * 8, ts.data(), 8, VK_QUERY_RESULT_64_BIT);
        const auto d = [&](size_t a, size_t b) { return ts[b] > ts[a] ? double(ts[b] - ts[a]) * times.period / 1e6 : 0.0; };
        times.uploads_gpu += d(0, 1);
        times.batches_gpu += d(0, k + 1);
        times.phase_ms[PHASE_OTHER] += d(0, 1);
        for (size_t i = 0; i < k; ++i) {
            const phase_note &p = slot.phases[i];
            const double t = d(1 + i, 2 + i);
            times.phase_ms[p.kind] += t;
            ++times.phase_n[p.kind];
            if (p.kind == PHASE_PASS || p.kind == PHASE_CLEAR || p.kind == PHASE_EDRAM) {
                auto &v = times.pass_ms[{p.width | (p.kind == PHASE_CLEAR ? 0x10000u : p.kind == PHASE_EDRAM ? 0x20000u : 0u), p.height, p.samples, p.formats,
                                         p.kind == PHASE_EDRAM ? p.count / 16 * 16 : p.count}];
                v.first += t;
                ++v.second;
            }
        }
        static FILE *log = [] { const char *p = test_env("XBOX360_BATCH_LOG"); return p ? std::fopen(p, "w") : nullptr; }();
        if (log) {
            const auto &m = slot.makeup;
            std::fprintf(log, "%.4f %.4f %u %u %u %u %u %u %u %u %u %llu\n", d(0, 1), d(0, k + 1), m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], slot.parts,
                         static_cast<unsigned long long>(slot.interp_cost));
        }
    } else if (slot.queries && !slot.kinds.empty()) {
        std::vector<u64> ts(slot.kinds.size() + 2);
        vkGetQueryPoolResults(device, slot.queries, 0, static_cast<u32>(ts.size()), ts.size() * 8, ts.data(), 8, VK_QUERY_RESULT_64_BIT);
        const auto d = [&](size_t a, size_t b) { return ts[b] > ts[a] ? double(ts[b] - ts[a]) * times.period / 1e6 : 0.0; };
        times.uploads_gpu += d(0, 1);
        if (times.whole) {
            times.batches_gpu += d(0, slot.kinds.size() + 1);
            gpu_busy_ns.fetch_add(static_cast<u64>(d(0, slot.kinds.size() + 1) * 1e6), std::memory_order_relaxed);
            // XBOX360_BATCH_LOG=path: each batch's GPU time and makeup, a line each.
            static FILE *log = [] { const char *p = test_env("XBOX360_BATCH_LOG"); return p ? std::fopen(p, "w") : nullptr; }();
            if (log) {
                const auto &k = slot.makeup;
                std::fprintf(log, "%.4f %.4f %u %u %u %u %u %u %u %u %u %llu\n", d(0, 1), d(0, slot.kinds.size() + 1), k[0], k[1], k[2], k[3], k[4], k[5], k[6], k[7],
                             slot.parts, static_cast<unsigned long long>(slot.interp_cost));
            }
        }
        // XBOX360_RENDER_TIMES=3: each traced batch's GPU time, its uploads and each command's.
        if (slot.traced && times.each) {
            std::fprintf(stderr, "[xenos batch] %zu commands, GPU %.3f ms (uploads %.3f):", slot.kinds.size(), d(0, slot.kinds.size() + 1), d(0, 1));
            for (size_t n = 0; n < slot.kinds.size(); ++n) std::fprintf(stderr, " %c%.3f", "drc"[slot.kinds[n]], d(n + 1, n + 2));
            std::fprintf(stderr, "\n");
        }
        for (size_t n = 0; n < slot.kinds.size() && !times.whole; ++n) {
            const double t = d(n + 1, n + 2);
            if (slot.kinds[n] == 0) {
                times.draws_gpu += t;
                ++times.draws;
                if (n < slot.draw_keys.size() && slot.draw_keys[n].ps) {
                    auto &v = times.by_shader[{slot.draw_keys[n].ps, slot.draw_keys[n].vs ^ (slot.draw_keys[n].ps_words >> 31)}]; // (its lowest bit: interpreted)
                    v.ms += t;
                    ++v.n;
                    v.longest = std::max(v.longest, t);
                    v.ps_words = slot.draw_keys[n].ps_words;
                }
            } else if (slot.kinds[n] == 1) {
                times.resolves_gpu += t;
            } else {
                times.clears_gpu += t;
            }
        }
    }
    slot.kinds.clear();
    free_made(slot.made);
    if (pool_idle && batch_number % POOL_TRIM_EVERY == 0) trim_pools();
    slot.used = false;
    completed = slot.number;
    finished_submission.store(completed, std::memory_order_release);
    // A composed picture's publication (present), once its batch is done.
    for (auto &ready : slot.on_retire) ready();
    slot.on_retire.clear();
    // The words waiting for this batch (and those before it).
    size_t done = 0;
    while (done < later_writes.size() && later_writes[done].after <= completed) {
        write_now(later_writes[done].at, later_writes[done].stored);
        ++done;
    }
    later_writes.erase(later_writes.begin(), later_writes.begin() + static_cast<std::ptrdiff_t>(done));
    const auto t2 = job_times::clock::now();
    job_now.results_ns += ns_between(t1, t2);
    if (times.on) {
        times.waited += job_times::ms(t0, t1);
        times.readback += job_times::ms(t1, t2);
    }
}

VkImageView xenos_renderer::picture_view(VkImage img, VkFormat format, bool swap, bool reverse) {
    std::array<VkComponentSwizzle, 4> c = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A};
    if (swap) std::swap(c[0], c[2]);
    if (reverse) std::reverse(c.begin(), c.end());
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.components = {c[0], c[1], c[2], c[3]};
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView v{};
    if (vkCreateImageView(device, &vi, nullptr, &v) != VK_SUCCESS) return VK_NULL_HANDLE;
    viewed_images[v] = {vi};
    return v;
}

bool xenos_renderer::parts_written(u64 serial, u32 begin, u32 end, u32 pitch, u32 texel_log2, u32 width, u32 height, std::vector<VkRect2D> &parts) const {
    if (range_floor > serial) return false;
    u64 texels = 0;
    // Another surface's resolve (texels of another size or another pitch) with this one written over it since: what is left of it
    // here means nothing as this texture's texels, and the image keeps what it had there. Rise of the Tomb Raider's shadow atlas,
    // 1024x1024, a few tiles of 256x256 resolved into it each picture where a surface of 1280 had been: all of it decoded, and that
    // surface converted for it. Nothing of this one's since: all of it (it may be read so on purpose). XBOX360_PARTS_OVER=0: always.
    static const bool over = !(test_env("XBOX360_PARTS_OVER") && test_env("XBOX360_PARTS_OVER")[0] == '0');
    std::vector<std::pair<u32, u32>> own; // the bytes from the first to the last tile of each newer write of this one's
    for (auto w = range_writes.rbegin(); w != range_writes.rend() && w->serial > serial; ++w) {
        if (w->begin >= end || w->end <= begin) continue;
        if (!w->pitch) return false;
        if (w->pitch != pitch || w->texel_log2 != texel_log2) {
            if (over && std::ranges::any_of(own, [&](const auto &o) { return o.first < w->end && o.second > w->begin; })) continue;
            return false;
        }
        // Surfaces of one pitch and texel size whole 32x32 tiles apart: the one's tiles are the other's (of 8- and 16-bit
        // texels a tile is no whole step of the banks: only from the same address).
        const i64 apart = i64{w->begin} - i64{begin}, tile = i64{1024} << texel_log2, per_row = pitch / 32;
        if (apart % tile || (apart && texel_log2 < 2)) return false;
        const i64 tiles = apart / tile, row = (tiles >= 0 ? tiles : tiles - per_row + 1) / per_row, column = tiles - row * per_row;
        const i64 x0 = column * 32 + w->x, y0 = row * 32 + w->y, x1 = x0 + w->w, y1 = y0 + w->h;
        if (x1 > i64{pitch}) return false; // (on into the next row of tiles)
        const i64 left = std::max<i64>(x0, 0), top = std::max<i64>(y0, 0), right = std::min<i64>(x1, width), bottom = std::min<i64>(y1, height);
        if (right <= left || bottom <= top) continue; // (past its edges)
        if (texel_log2 >= 2)
            own.emplace_back(begin + static_cast<u32>((top / 32 * per_row + left / 32) * tile), begin + static_cast<u32>(((bottom - 1) / 32 * per_row + (right - 1) / 32 + 1) * tile));
        const VkRect2D part{{static_cast<i32>(left), static_cast<i32>(top)}, {static_cast<u32>(right - left), static_cast<u32>(bottom - top)}};
        if (std::ranges::any_of(parts, [&](const VkRect2D &p) {
                return p.offset.x <= part.offset.x && p.offset.y <= part.offset.y && p.offset.x + static_cast<i32>(p.extent.width) >= right &&
                       p.offset.y + static_cast<i32>(p.extent.height) >= bottom;
            }))
            continue;
        parts.push_back(part);
        texels += u64{part.extent.width} * part.extent.height;
        if (parts.size() > 8 || texels >= u64{width} * height) return false; // (as much as the whole)
    }
    return true;
}

// A picture's place taken. It may be bound earlier in this batch: freed with the batch. One an encode put off still reads is
// kept on until that has run or been dropped (parked_pictures), and those no longer read go with this batch.
void xenos_renderer::let_go_picture(const picture &gone, batch_resources &made) {
    const auto free = [&](const picture &p) {
        if (p.swapped) made.views.push_back(p.swapped);
        for (VkImageView v : p.reversed)
            if (v) made.views.push_back(v);
        if (p.img.handle) made.images.push_back(p.img);
    };
    std::erase_if(parked_pictures, [&](const picture &p) {
        if (picture_read(p.img.view)) return false;
        free(p);
        return true;
    });
    if (gone.img.handle && picture_read(gone.img.view)) parked_pictures.push_back(gone);
    else free(gone);
}

bool xenos_renderer::picture_for(u32 dest, u32 width, u32 height, VkFormat format, bool swap, batch_resources &made, bool storage, bool by_view) {
    picture &kept = pictures[dest];
    image &pic = kept.img;
    if (pic.handle && pic.width == width && pic.height == height && pic.format == format && kept.swap == swap && kept.storage == storage &&
        kept.by_view == by_view)
        return true;
    let_go_picture(kept, made);
    kept = {};
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.components = {VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_A};
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    // (One a view's resolve writes itself, view_dests, or a depth resolve's conversion.)
    const VkImageUsageFlags written_too = storage || by_view ? VK_IMAGE_USAGE_STORAGE_BIT : 0;
    kept.storage = storage;
    kept.by_view = by_view;
    if (!make_image(width, height, format, VK_SAMPLE_COUNT_1_BIT,
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | written_too, pic) ||
        (vi.image = pic.handle, vkCreateImageView(device, &vi, nullptr, &kept.swapped) != VK_SUCCESS)) {
        made.images.push_back(pic);
        pictures.erase(dest);
        return false;
    }
    viewed_images[kept.swapped] = {vi};
    return true;
}

void xenos_renderer::write_now(u32 at, u32 stored) {
    if (!memory || !memory->ram || u64{at} + 4 > memory->ram_size) {
        if (deferred_error.empty()) deferred_error = "xenos renderer: a write after the batches is outside RAM";
        return;
    }
    std::memcpy(memory->ram + at, &stored, 4);
    jsm::g_ram_write_log.note(memory->ram + at, 4);
}

// Guest RAM as one storage buffer (VK_EXT_external_memory_host), for the query blocks the GPU writes.
// Made once (again where the machine's RAM moved, the batches in flight finished first); where it
// cannot be, the CPU's path from the start (never both: the running count is one or the other's).
bool xenos_renderer::import_ram() {
    if (!memory || !memory->ram || !memory->ram_size) return false;
    if (ram_import.buffer && ram_import.base == memory->ram && ram_import.size == memory->ram_size) return true;
    const auto give_up = [&](const char *why) {
        report_unmodelled("xenos renderer", why);
        std::fprintf(stderr, "[xenos renderer] occlusion query blocks: %s; written by the CPU at retirement\n", why);
        ram_import.failed = true;
        counts_on_gpu = false;
        if (zpd_running.handle) {
            // Counted on the GPU till now (every batch done: the re-import's wait): the CPU's
            // from here.
            complete(true);
            vmaInvalidateAllocation(vk->allocator, zpd_running.allocation, 0, VK_WHOLE_SIZE);
            std::memcpy(&zpass_count, zpd_running.mapped, 8);
        }
        return false;
    };
    if (ram_import.failed) return false;
    if (ram_import.buffer) {
        complete(true);
        release_ram_import();
    }
    const VkDeviceSize align = vk->host_pointer_alignment;
    const auto at = reinterpret_cast<uintptr_t>(memory->ram);
    if (!align || at % align || memory->ram_size % align) return give_up("guest RAM not aligned for a host pointer import");
    if (vk->props.limits.maxStorageBufferRange < memory->ram_size) return give_up("guest RAM larger than one storage buffer may be");
    const auto host_pointer_properties =
        reinterpret_cast<PFN_vkGetMemoryHostPointerPropertiesEXT>(vkGetDeviceProcAddr(device, "vkGetMemoryHostPointerPropertiesEXT"));
    if (!host_pointer_properties) return give_up("vkGetMemoryHostPointerPropertiesEXT missing");
    VkMemoryHostPointerPropertiesEXT hp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (host_pointer_properties(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, memory->ram, &hp) != VK_SUCCESS ||
        !hp.memoryTypeBits)
        return give_up("guest RAM's host pointer refused by the device");
    VkExternalMemoryBufferCreateInfo eb{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    eb.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.pNext = &eb;
    bi.size = memory->ram_size;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device, &bi, nullptr, &ram_import.buffer) != VK_SUCCESS) return give_up("guest RAM's buffer could not be made");
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(device, ram_import.buffer, &req);
    const u32 types = hp.memoryTypeBits & req.memoryTypeBits;
    if (!types) {
        release_ram_import();
        return give_up("no memory type for guest RAM's import");
    }
    VkImportMemoryHostPointerInfoEXT imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT};
    imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    imp.pHostPointer = memory->ram;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.pNext = &imp;
    ai.allocationSize = memory->ram_size;
    ai.memoryTypeIndex = static_cast<u32>(std::countr_zero(types));
    if (vkAllocateMemory(device, &ai, nullptr, &ram_import.memory) != VK_SUCCESS ||
        vkBindBufferMemory(device, ram_import.buffer, ram_import.memory, 0) != VK_SUCCESS) {
        release_ram_import();
        return give_up("guest RAM could not be imported");
    }
    if (!zpd_running.handle) {
        if (!make_buffer(ZPD_RUNNING_BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, zpd_running)) {
            release_ram_import();
            return give_up("the running count's buffer could not be made");
        }
        std::memset(zpd_running.mapped, 0, ZPD_RUNNING_BYTES);
        vmaFlushAllocation(vk->allocator, zpd_running.allocation, 0, VK_WHOLE_SIZE);
    }
    ram_import.base = memory->ram;
    ram_import.size = memory->ram_size;
    std::fprintf(stderr, "[xenos renderer] occlusion query blocks written by the GPU: guest RAM imported (%llu MB)\n",
                 static_cast<unsigned long long>(memory->ram_size >> 20));
    return true;
}

void xenos_renderer::release_ram_import() {
    if (ram_import.buffer) vkDestroyBuffer(device, ram_import.buffer, nullptr);
    if (ram_import.memory) vkFreeMemory(device, ram_import.memory, nullptr);
    ram_import.buffer = {};
    ram_import.memory = {};
    ram_import.base = nullptr;
    ram_import.size = 0;
}

void xenos_renderer::settle_samples(in_flight &slot) {
    const bool gpu = slot.zpd_on_gpu;
    slot.zpd_on_gpu = false;
    // The GPU's endian swap of a word for the block (the CP's gpu_swap).
    const auto swapped = [](u32 v, u32 mode) {
        switch (mode & 3) {
            case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
            case 2: return std::byteswap(v);
            case 3: return (v << 16) | (v >> 16);
            default: return v;
        }
    };
    if (gpu && !zpd_verify) {
        // Written by the GPU at the batch's end (draw: its count pass).
        if (zpd_reuse) {
            vmaInvalidateAllocation(vk->allocator, slot.zpd_results.allocation, 0, VK_WHOLE_SIZE);
            const u64 *count = static_cast<const u64 *>(slot.zpd_results.mapped) + std::max<u32>(slot.zpd_queries, 1);
            for (const auto &s : slot.zpd) {
                if (!s.write || s.query == ~0u) continue;
                const u32 v = swapped(static_cast<u32>(*count++), s.endian);
                if (s.reused) zpd_reuse->check(*s.reused, {v, 0, 0, 0, v, 0, 0, 0});
            }
        }
        slot.zpd.clear();
        return;
    }
    u32 queries = 0;
    for (const auto &s : slot.zpd)
        if (!s.write) queries = std::max(queries, s.query + 1);
    std::vector<u64> samples(queries);
    // (A lost device's queries never end: not waited for.)
    const bool lost = vk->device_lost.load(std::memory_order_relaxed);
    if (queries && (lost || vkGetQueryPoolResults(device, slot.samples, 0, queries, queries * sizeof(u64), samples.data(), sizeof(u64),
                                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS)) {
        if (!lost) report_unmodelled("xenos renderer", "an occlusion query's results could not be read: its draws counted 1,000 samples each (visible)");
        std::fill(samples.begin(), samples.end(), 1000);
    }
    // XBOX360_ZPD_COUNTS=n[,frame]: the first n blocks written (-1 all; from that frame on), with the
    // samples since the one before (CPU path: not with XBOX360_ZPD_ON_GPU=1).
    static long shown = test_env("XBOX360_ZPD_COUNTS") ? std::atol(test_env("XBOX360_ZPD_COUNTS")) : 0;
    static const u32 shown_from = [] {
        const char *e = test_env("XBOX360_ZPD_COUNTS");
        const char *comma = e ? std::strchr(e, ',') : nullptr;
        return comma ? static_cast<u32>(std::strtoul(comma + 1, nullptr, 0)) : 0u;
    }();
    static u64 last_written = 0;
    // XBOX360_ZPD_VERIFY=1 (with the GPU's blocks): the GPU's count for each block, as it wrote it.
    const u64 *gpu_counts = nullptr;
    u32 gpu_block = 0;
    if (gpu) {
        vmaInvalidateAllocation(vk->allocator, slot.zpd_results.allocation, 0, VK_WHOLE_SIZE);
        gpu_counts = static_cast<const u64 *>(slot.zpd_results.mapped) + std::max<u32>(slot.zpd_queries, 1);
    }
    // XBOX360_ZPD_EACH=n (a debugging aid): the first n counted draws' own samples (CPU path).
    static long each = test_env("XBOX360_ZPD_EACH") ? std::atol(test_env("XBOX360_ZPD_EACH")) : 0;
    for (const auto &s : slot.zpd) {
        if (!s.write) {
            zpass_count += samples[s.query];
            if (s.extra) {
                ++(samples[s.query] == s.extra ? fills_checked : fills_wrong)[s.endian & 7];
                if (static u32 said = 0; samples[s.query] != s.extra && said++ < 20)
                    std::fprintf(stderr, "[xenos zpd] a clear of %u samples (MSAA mode %u%s) counted %llu\n", s.extra, s.endian & 3, s.endian & 4 ? ", cut by the scissor" : "",
                                 static_cast<unsigned long long>(samples[s.query]));
            }
            if (each > 0) {
                --each;
                std::fprintf(stderr, "[xenos zpd each] query %u: %llu samples\n", s.query, static_cast<unsigned long long>(samples[s.query]));
            }
            continue;
        }
        zpass_count += s.extra;
        constexpr u32 MARKER = 0xfffffeedu; // Direct3D's "not yet written", as the CPU reads it
        if (std::byteswap(swapped(static_cast<u32>(zpass_count), s.endian)) == MARKER) ++zpass_count;
        if (s.query == ~0u) continue; // a draw past the pool's queries (its 1,000 added)
        if (gpu) {
            const u64 g = gpu_counts[gpu_block++];
            ++zpd_checked;
            if (g != zpass_count && ++zpd_mismatched <= 20)
                std::fprintf(stderr, "[xenos zpd] verify: block %08x the GPU wrote %llu, the CPU counts %llu\n", s.at,
                             static_cast<unsigned long long>(g), static_cast<unsigned long long>(zpass_count));
            if ((zpd_checked & (zpd_checked - 1)) == 0 && zpd_checked >= 1024)
                std::fprintf(stderr, "[xenos zpd] verify: %llu blocks compared, %llu differ\n", static_cast<unsigned long long>(zpd_checked),
                             static_cast<unsigned long long>(zpd_mismatched));
            continue;
        }
        const u32 v = static_cast<u32>(zpass_count);
        if (shown && s.frame >= shown_from) {
            if (shown > 0) --shown;
            std::fprintf(stderr, "[xenos zpd] frame %u block %08x: %llu samples since the last block (running %u)%s\n", s.frame, s.at,
                         static_cast<unsigned long long>(zpass_count - last_written), v, s.extra ? ", some draws not counted" : "");
        }
        last_written = zpass_count;
        // Total and Z pass (the A words; B, Z fail and stencil fail 0).
        const u32 words[8] = {v, 0, 0, 0, v, 0, 0, 0};
        u32 out[8];
        for (u32 n = 0; n < 8; ++n) out[n] = swapped(words[n], s.endian);
        // Written only where the block is still the query's: each word as it stood at the event, or as something on the way there
        // then has left it since (the marker, a word of the command processor's, an earlier query's result). And each store only
        // over the words just read: one the CPU makes meanwhile stands. (A game told of the work's end by an interrupt, which
        // does not wait for the results, frees the blocks: Far Cry 3 put a vertex shader there, and the GPU's own write, which
        // looks and then writes, went over it once in some fifteen runs. The machine stopped at the shader.)
        std::array<u32, 8> now;
        if (!s.compare || !memory || !memory->ram || u64{s.at} + 32 > memory->ram_size) {
            write_count_block(s.at, out, nullptr);
        } else {
            if (s.reused) zpd_reuse->at(*s.reused, zpd_reuse_test::BEFORE_LOOK);
            for (u32 n = 0; n < 8; ++n) now[n] = std::atomic_ref<u32>(*reinterpret_cast<u32 *>(memory->ram + s.at + 4 * n)).load(std::memory_order_acquire);
            const std::array<u32, 8> *const earlier = s.earlier ? zpd_results_written.find(s.at) : nullptr;
            bool changed = false;
            for (u32 n = 0; n < 8; ++n)
                changed |= now[n] != s.was[n] && now[n] != ZPD_MARK && !(earlier && now[n] == (*earlier)[n]) &&
                           std::ranges::none_of(s.marks, [&](const auto &m) { return m.first == n && m.second == now[n]; });
            zpd_early_again += s.earlier, zpd_early_changed += s.earlier && changed;
            if (changed) {
                zpd_left_zero += std::all_of(now.begin(), now.end(), [](u32 w) { return !w; });
                if (zpd_left_out++ < ZPD_CASES) say_left_out(s.at, s.was.data(), now.data(), s.earlier);
            } else if (!write_count_block(s.at, out, &now, s.reused.get()) && ++zpd_overtaken <= ZPD_CASES) {
                std::fprintf(stderr, "[xenos zpd] block %08x written by the game as its result was: the game's words stand\n", s.at);
            }
            if (s.reused) zpd_reuse->check(*s.reused, out);
        }
        zpd_results_written.put(s.at, out);
    }
    slot.zpd.clear();
}

// A query's block as the CPU sees the GPU's burst: whole once anything a reader waits on shows.
// Dishonored's pool (17559 title, 0x82742B18) spins while its last block's words 4 and 7 both hold
// the marker, then sums words 4 and 5 (the pass counts A and B) of every block; Direct3D waits on
// the pass counts. Written a word at a time in order, word 4 showed before word 5 (read as the
// marker, -275), and ARM lets other cores see stores in another order, so a query could sum
// markers and read hidden: the boat ride's heads came and went frame to frame (more in the GUI,
// whose renderer runs further behind). So: the words nobody waits on first; then, released, the
// pass counts as one 64-bit store; then word 7. XBOX360_ZPD_WORDWISE=1 (a test's): a word at a
// time in order, as before 2026-12-10. XBOX360_ZPD_DELAY_US=n (a test's): n microseconds between
// the stores, and before the first where the block was looked at, to widen the window a reader or a writer could fall into. With `seen`, the block as just read: each store only where those
// words still stand; false, and the rest left, at the first that do not.
bool xenos_renderer::write_count_block(u32 at, const u32 (&w)[8], const std::array<u32, 8> *seen, zpd_reused *reused) {
    static const bool wordwise = test_env("XBOX360_ZPD_WORDWISE") != nullptr;
    static const long delay_us = test_env("XBOX360_ZPD_DELAY_US") ? std::atol(test_env("XBOX360_ZPD_DELAY_US")) : 0;
    const auto pause = [] {
        if (delay_us > 0) std::this_thread::sleep_for(std::chrono::microseconds(delay_us));
    };
    if (!memory || !memory->ram || u64{at} + 32 > memory->ram_size) {
        if (deferred_error.empty()) deferred_error = "xenos renderer: a query's count block outside RAM";
        return false;
    }
    u8 *const p = memory->ram + at;
    bool whole = true;
    // A store of one word, or of two as one.
    const auto put = [&]<typename T>(u32 n, T) {
        T value, old;
        std::memcpy(&value, &w[n], sizeof value);
        std::atomic_ref<T> to(*reinterpret_cast<T *>(p + 4 * n));
        if (!seen) return to.store(value, std::memory_order_release);
        std::memcpy(&old, seen->data() + n, sizeof old);
        whole = whole && to.compare_exchange_strong(old, value, std::memory_order_acq_rel);
    };
    if (wordwise || (at & 7)) {
        if (!wordwise) report_unmodelled("xenos renderer", "a query's count block not 8-byte aligned: its words in order", at);
        for (u32 n = 0; n < 8; ++n) {
            // Word 5 about to go in: the guest's marker back in word 4 means it read the block
            // (and marked it again) with word 5 still unwritten.
            if (n == 5 && std::memcmp(p + 16, &w[4], 4) != 0) {
                static std::atomic<u32> raced{0};
                const u32 k = raced.fetch_add(1, std::memory_order_relaxed) + 1;
                if (k <= 20 || (k & (k - 1)) == 0)
                    std::fprintf(stderr, "[xenos zpd] block %08x read by the guest before its word 5 was written (%u so far)\n", at, k);
            }
            put(n, u32{});
            pause();
        }
    } else {
        const auto test = [&](zpd_reuse_test::place here) {
            pause();
            if (reused) zpd_reuse->at(*reused, here);
        };
        if (seen) test(zpd_reuse_test::BEFORE_STORES);
        put(0, u64{}), put(2, u64{}), put(6, u32{});
        test(zpd_reuse_test::BEFORE_COUNTS);
        put(4, u64{});
        test(zpd_reuse_test::BEFORE_LAST);
        put(7, u32{});
    }
    jsm::g_ram_write_log.note(p, 32);
    return whole;
}

void xenos_renderer::write_after(u32 at, u32 stored) {
    if (completed >= submissions && later_writes.empty()) {
        write_now(at, stored);
        return;
    }
    later_writes.push_back({submissions, at, stored});
}

bool xenos_renderer::cut_by_pages(const deferred_encode &e) {
    // XBOX360_CUT_ENCODES=0 (a test's): none.
    static const bool on = !(test_env("XBOX360_CUT_ENCODES") && test_env("XBOX360_CUT_ENCODES")[0] == '0');
    return on && e.picture && !e.words && e.extent && e.pitch && !(e.dest & 0xfff) && !(e.info & 8) && X::texel_bytes_log2((e.info >> 7) & 0x3f) == 2;
}

bool xenos_renderer::writes_pages(const deferred_encode &e, u64 first, u64 last) {
    const u64 at = e.dest >> 12;
    if (!cut_by_pages(e)) return !e.extent || (at < last && (u64{e.dest} + e.extent + 0xfff) >> 12 > first);
    const u64 across = (e.pitch + 31) / 32, left = e.rect_x / 32, right = (e.rect_x + e.rect_w + 31) / 32;
    const u64 top = e.rect_y / 32, bottom = (e.rect_y + e.rect_h + 31) / 32;
    if (at + (bottom - 1) * across + right <= first || at + top * across + left >= last) return false;
    for (u64 row = std::max(top, first > at ? (first - at) / across : 0); row < bottom && at + row * across + left < last; ++row)
        if (at + row * across + right > first) return true;
    return false;
}

void xenos_renderer::cut_encode(const deferred_encode &e, u64 first, u64 last, std::vector<deferred_encode> *in, std::vector<deferred_encode> &out) {
    const u64 at = e.dest >> 12, across = (e.pitch + 31) / 32;
    const u32 left = e.rect_x / 32, right = (e.rect_x + e.rect_w + 31) / 32, top = e.rect_y / 32, bottom = (e.rect_y + e.rect_h + 31) / 32;
    const auto part = [&](u32 x0, u32 x1, u32 y0, u32 y1, bool inside) {
        if (x0 >= x1 || y0 >= y1 || (inside && !in)) return;
        deferred_encode p = e;
        p.rect_x = std::max(e.rect_x, x0 * 32), p.rect_y = std::max(e.rect_y, y0 * 32);
        p.rect_w = std::min(e.rect_x + e.rect_w, x1 * 32) - p.rect_x, p.rect_h = std::min(e.rect_y + e.rect_h, y1 * 32) - p.rect_y;
        p.groups_x = (p.rect_w + 7) / 8, p.groups_y = (p.rect_h + 7) / 8;
        const u32 rect[4] = {p.rect_x, p.rect_y, p.rect_w, p.rect_h}; // (resolve_push begins with them)
        std::memcpy(p.push.data(), rect, sizeof rect);
        (inside ? *in : out).push_back(std::move(p));
    };
    // Each row of tiles: what of it lies before the pages, in them and past them. Rows alike are one part.
    u32 begun = top, from = 0, to = 0;
    const auto rows = [&](u32 end) {
        part(left, from, begun, end, false), part(from, to, begun, end, true), part(to, right, begun, end, false);
        begun = end;
    };
    for (u32 row = top; row < bottom; ++row) {
        const u64 begin = at + row * across;
        const u32 a = static_cast<u32>(std::clamp<u64>(first > begin ? first - begin : 0, left, right));
        const u32 b = static_cast<u32>(std::clamp<u64>(last > begin ? last - begin : 0, a, right));
        if (row != top && (a != from || b != to)) rows(row);
        from = a, to = b;
    }
    rows(bottom);
}

// The batch being recorded leaves the copy's bytes in it but for those of the encodes still put off.
void xenos_renderer::mark_ready(gpu_memory &m) {
    m.writer = submissions + 1; // the batch being recorded
    // The pages those put off still write (writes_pages), as runs in order: looked for once, and each copy's pages walked beside them.
    // (Each open page asked every encode until 2026-12-31: a quarter of the render thread's work on Rise of the Tomb Raider's ridge.)
    std::vector<std::pair<u64, u64>> put_off;
    for (const deferred_encode &e : m.pending) {
        const u64 at = e.dest >> 12;
        if (!e.extent) put_off.emplace_back(0, ~0ull);
        else if (!cut_by_pages(e)) put_off.emplace_back(at, (u64{e.dest} + e.extent + 0xfff) >> 12);
        else {
            const u64 across = (e.pitch + 31) / 32, left = e.rect_x / 32, right = (e.rect_x + e.rect_w + 31) / 32;
            for (u64 row = e.rect_y / 32; row < (e.rect_y + e.rect_h + 31) / 32; ++row) {
                const std::pair<u64, u64> run{at + row * across + left, at + row * across + right};
                if (!put_off.empty() && put_off.back().second == run.first) put_off.back().second = run.second;
                else put_off.push_back(run);
            }
        }
    }
    std::ranges::sort(put_off);
    // Its pages' bytes are there once this batch is done: not those one left put off still writes.
    const std::lock_guard held(kept_lock);
    for (auto &[base, k] : kept_copies) {
        if (k.bytes.handle != m.bytes.handle) continue;
        const u64 first = u64{base} >> 12;
        u64 until = 0; // where the runs that begin at or before the page end
        for (size_t i = 0, next = 0; i < k.pages.size(); ++i) {
            if (k.pages[i].ready != kept_copy::NOT_READY) continue;
            for (; next < put_off.size() && put_off[next].first <= first + i; ++next) until = std::max(until, put_off[next].second);
            if (until <= first + i) k.pages[i].ready = m.writer;
        }
    }
}

void xenos_renderer::drop_pages(gpu_memory &m, const page_ranges &over) {
    bool any = false;
    for (const auto &[first, last] : over) {
        if (std::ranges::none_of(m.pending, [&](const deferred_encode &e) { return cut_by_pages(e) && writes_pages(e, first, last); })) continue;
        std::vector<deferred_encode> stay;
        for (deferred_encode &e : m.pending)
            if (cut_by_pages(e) && writes_pages(e, first, last)) cut_encode(e, first, last, nullptr, stay), ++encodes_cut;
            else stay.push_back(std::move(e));
        m.pending = std::move(stay);
        any = true;
    }
    if (any) mark_ready(m);
}

void xenos_renderer::mark_put_off(const gpu_memory &m, kept_copy &k, u32 base, u64 first, u64 last) {
    const auto mark = [&](u64 from, u64 to) {
        for (u64 page = std::max(from, first); page < std::min(to, last); ++page)
            if (const u64 i = page - (base >> 12); i < k.pages.size()) k.pages[i].ready = kept_copy::NOT_READY;
    };
    for (const deferred_encode &e : m.pending) {
        const u64 at = e.dest >> 12, across = (e.pitch + 31) / 32;
        if (!cut_by_pages(e)) {
            mark(at, e.extent ? (u64{e.dest} + e.extent + 0xfff) >> 12 : last);
            continue;
        }
        for (u64 row = e.rect_y / 32; row * 32 < u64{e.rect_y} + e.rect_h; ++row) mark(at + row * across + e.rect_x / 32, at + row * across + (e.rect_x + e.rect_w + 31) / 32);
    }
}

bool xenos_renderer::flush_encodes(VkCommandBuffer cb, VkDescriptorPool pool, batch_resources &made, gpu_memory &m, bool timed, u64 lo, u64 hi) {
    if (m.pending.empty()) return true;
    std::vector<deferred_encode> run;
    const u64 page_lo = lo >> 12, page_hi = (std::min<u64>(hi, u64{1} << 32) + 0xfff) >> 12;
    if (lo == 0 && hi == ~0ull) {
        run = std::move(m.pending);
        m.pending.clear();
    } else if (std::ranges::all_of(m.pending, [&](const deferred_encode &e) { return cut_by_pages(e) || !writes_pages(e, page_lo, page_hi); })) {
        // Their parts in those pages alone.
        if (std::ranges::none_of(m.pending, [&](const deferred_encode &e) { return writes_pages(e, page_lo, page_hi); })) return true;
        std::vector<deferred_encode> stay;
        for (deferred_encode &e : m.pending)
            if (writes_pages(e, page_lo, page_hi)) cut_encode(e, page_lo, page_hi, &run, stay), ++encodes_cut;
            else stay.push_back(std::move(e));
        m.pending = std::move(stay);
    } else {
        // (Newest first: one chosen adds its own bytes to what the older ones are looked at for. One whose extent is not
        // known counts as the whole copy.)
        std::vector<std::pair<u64, u64>> wanted{{lo, hi}};
        std::vector<char> chosen(m.pending.size());
        bool any = false;
        for (size_t i = m.pending.size(); i-- > 0;) {
            const deferred_encode &e = m.pending[i];
            const u64 from = e.dest, to = e.extent ? u64{e.dest} + e.extent : ~0ull;
            if (std::ranges::any_of(wanted, [&](const auto &w) { return from < w.second && to > w.first; })) chosen[i] = 1, any = true, wanted.emplace_back(from, to);
        }
        if (!any) return true;
        std::vector<deferred_encode> stay;
        for (size_t i = 0; i < m.pending.size(); ++i) (chosen[i] ? run : stay).push_back(std::move(m.pending[i]));
        m.pending = std::move(stay);
    }
    mark_ready(m);
    if (run.empty()) return true;
    const phase_note was = phase_now;
    if (timed && times.phases) phase(PHASE_ENCODE);
    // The pixels' copies and earlier writes into the copy before the encodes; each encode after the last (they may
    // overlap: the newest last).
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    {
        VkPipelineStageFlags a = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, b = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        widen(a, b, mb.srcAccessMask, mb.dstAccessMask);
        vkCmdPipelineBarrier(cb, a, b, 0, 1, &mb, 0, nullptr, 0, nullptr);
    }
    VkPipeline bound = VK_NULL_HANDLE;
    bool ok = true, first = true;
    for (auto &e : run) {
        if (ok) {
            // (One whose pixels are its picture's: the direct pass, from the picture.)
            const bool pictured = e.picture != VK_NULL_HANDLE;
            VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            dai.descriptorPool = pool;
            dai.descriptorSetCount = 1;
            dai.pSetLayouts = pictured ? &resolve_direct_set_layout : &resolve_set_layout;
            VkDescriptorSet set{};
            if (vkAllocateDescriptorSets(device, &dai, &set) != VK_SUCCESS) {
                ok = false;
            } else {
                const VkDescriptorImageInfo from_picture{vk->sampler_nearest, e.words ? e.words : e.picture, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                const VkDescriptorBufferInfo infos[3] = {{e.pixels.handle, 0, VK_WHOLE_SIZE},
                                                         {e.stencil.handle ? e.stencil.handle : dummy_vertices.handle, 0, VK_WHOLE_SIZE},
                                                         {m.bytes.handle, 0, VK_WHOLE_SIZE}};
                VkWriteDescriptorSet writes[3]{};
                for (u32 i = 0; i < 3; ++i)
                    writes[i] = pictured && i < 2
                                    ? VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &from_picture, nullptr, nullptr}
                                    : VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &infos[i], nullptr};
                vkUpdateDescriptorSets(device, 3, writes, 0, nullptr);
                if (const VkPipeline own = e.words ? words_pipeline : pictured ? resolve_direct_pipelines[0] : resolve_pipeline; own != bound)
                    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, bound = own);
                const VkPipelineLayout own_layout = pictured ? resolve_direct_layout : resolve_layout;
                if (!first) {
                    VkMemoryBarrier between{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                    between.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                    between.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
                    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &between, 0, nullptr, 0, nullptr);
                }
                first = false;
                vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, own_layout, 0, 1, &set, 0, nullptr);
                vkCmdPushConstants(cb, own_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, static_cast<u32>(e.push.size()), e.push.data());
                vkCmdDispatch(cb, e.groups_x, e.groups_y, 1);
                ++recording_makeup[6];
                ++encodes_flushed;
            }
        }
        if (e.pixels.handle) made.buffers.push_back(e.pixels);
        if (e.stencil.handle) made.buffers.push_back(e.stencil);
    }
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, 1, &mb, 0, nullptr, 0, nullptr);
    if (timed && times.phases) phase(was);
    return ok;
}

bool xenos_renderer::picture_read(VkImageView picture) const {
    for (const auto &[base, m] : memories)
        for (const deferred_encode &e : m.pending)
            if (e.picture == picture) return true;
    return false;
}

// Those that read the picture's pixels in that rectangle.
bool xenos_renderer::flush_picture_readers(VkCommandBuffer cb, VkDescriptorPool pool, batch_resources &made, VkImageView picture, u32 x, u32 y, u32 w, u32 h) {
    bool ok = true;
    for (auto &[base, m] : memories)
        if (std::ranges::any_of(m.pending, [&](const deferred_encode &e) {
                const u32 ex = e.picture_x + e.rect_x, ey = e.picture_y + e.rect_y;
                return e.picture == picture && ex < x + w && x < ex + e.rect_w && ey < y + h && y < ey + e.rect_h;
            })) ok &= flush_encodes(cb, pool, made, m, false);
    return ok;
}

void xenos_renderer::drop_encodes(batch_resources &made, gpu_memory &m) {
    for (auto &e : m.pending) {
        if (e.pixels.handle) made.buffers.push_back(e.pixels);
        if (e.stencil.handle) made.buffers.push_back(e.stencil);
        ++encodes_dropped;
    }
    m.pending.clear();
}

void xenos_renderer::complete(bool wait) {
    // Oldest first: the slots after the next one to be used, round the ring.
    for (u32 i = 0; i < in_flight_most; ++i) {
        in_flight &slot = slots[(next_slot + i) % in_flight_most];
        if (!slot.used) continue;
        // (A lost device's batches are retired as they are: their fences need never signal.)
        if (!wait && (!await_submitted(slot.handed, 0) || (vkGetFenceStatus(device, slot.fence) != VK_SUCCESS && !vk->device_lost.load(std::memory_order_relaxed)))) break;
        retire(slot);
    }
}

void xenos_renderer::take_back(u8 *ram, const u32 *pages, const u64 *serials, u32 count, bool *done, u64 &wait_for) {
    const std::lock_guard held(kept_lock);
    u32 worst = 0; // what keeps a page, the least passing first: 1 a partial copy, 2 not recorded, 3 an encode put off, 4 in flight
    u64 newest = 0;
    const u64 finished = finished_submission.load(std::memory_order_acquire);
    for (u32 n = 0; n < count; ++n) {
        const u32 at = pages[n];
        kept_copy *from = nullptr;
        kept_copy::page_state *state = nullptr;
        u32 base = 0;
        bool part = false;
        for (auto &[b, k] : kept_copies) {
            if (b >= at + 0x1000) break;
            if (u64{b} + k.size <= at) continue;
            auto &p = k.pages[(at >> 12) - (b >> 12)];
            // A copy that begins or ends inside the page: another may hold the rest, so the whole copies' release does it.
            part |= !p.taken && (b > at || u64{b} + k.size < u64{at} + 0x1000);
            if (!p.taken && (!state || p.serial > state->serial)) from = &k, state = &p, base = b;
        }
        const u32 why = part || !state || state->serial < serials[n] ? 1 : state->ready == kept_copy::NOT_READY ? 2 : state->ready > finished ? 3 : 0;
        take_counts[why].fetch_add(1, std::memory_order_relaxed);
        if (why == 3) newest = std::max(newest, state->ready);
        if (why) {
            const u32 kind = part ? 1 : why + 1;
            worst = worst ? std::min(worst, kind) : kind;
            continue;
        }
        vmaInvalidateAllocation(vk->allocator, from->bytes.allocation, at - base, 0x1000);
        std::memcpy(ram + at, static_cast<const u8 *>(from->bytes.mapped) + (at - base), 0x1000);
        jsm::g_ram_write_log.note(ram + at, 0x1000);
        for (auto &[b, k] : kept_copies)
            if (b < at + 0x1000 && u64{b} + k.size > at) k.pages[(at >> 12) - (b >> 12)].taken = true;
        done[n] = true;
    }
    wait_for = worst == 4 ? newest : worst == 3 ? X::renderer_port::TAKE_PUT_OFF : worst == 2 ? X::renderer_port::TAKE_UNRECORDED : 0;
}

bool xenos_renderer::wait_finished(u64 number, u32 most_us) const {
    // (Polled: the worker retires a batch after each job, and at once where it has none.)
    for (const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(most_us); finished_submission.load(std::memory_order_acquire) < number;) {
        if (std::chrono::steady_clock::now() > until) return false;
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    return true;
}

void xenos_renderer::complete_to(u64 number) {
    for (u32 i = 0; i < in_flight_most; ++i) {
        in_flight &slot = slots[(next_slot + i) % in_flight_most];
        if (!slot.used) continue;
        if (slot.number > number) break;
        retire(slot);
    }
}

bool xenos_renderer::release_kept(u32 begin, u32 end, u32 &out_begin, u32 &out_end, std::string &error) {
    out_begin = out_end = 0;
    // (Kept copies only: one a readback still writes into RAM goes by the retired-serial rule.)
    bool any = false;
    for (const auto &[base, m] : memories)
        if (m.kept && base < end && u64{base} + m.size > begin) any = true;
    if (!any) return true;
    // The newest batch that writes one of them done, then each copy there into RAM as it is (its bytes are the range's as
    // RAM holds them) and let go: its buffer once the batches in flight, whose draws may read it, have retired. Batches
    // after that one are not waited for (XBOX360_RELEASE_WAIT_ALL=1: every batch, as before 2026-12-15: Rise of the Tomb
    // Raider's CPU writes each frame's data over the last one's resolves, and waited ~35 ms a time, 50 times a second).
    // With encodes put off, every batch: they go in a submission of their own, in the next slot.
    static const bool wait_all = test_env("XBOX360_RELEASE_WAIT_ALL") && test_env("XBOX360_RELEASE_WAIT_ALL")[0] == '1';
    bool put_off = false;
    u64 writer = 0;
    for (const auto &[base, m] : memories)
        if (m.kept && base < end && u64{base} + m.size > begin) put_off |= !m.pending.empty(), writer = std::max(writer, m.writer);
    if (wait_all || put_off) complete(true);
    else complete_to(writer);
    if (put_off) {
        submit_drain();
        in_flight &slot = slots[next_slot];
        vkResetDescriptorPool(device, slot.pool, 0);
        VkCommandBuffer cb = vk->begin_oneshot();
        bool flushed = true;
        for (auto &[base, m] : memories)
            if (m.kept && base < end && u64{base} + m.size > begin) flushed &= flush_encodes(cb, slot.pool, slot.made, m, false);
        if (host_barriers) {
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        } else
            ++host_barriers_left;
        end_oneshot(cb);
        for (auto &b : slot.made.buffers) free_buffer(b);
        free_slices(slot.made);
        slot.made.buffers.clear();
        vkResetDescriptorPool(device, slot.pool, 0);
        if (!flushed && error.empty()) error = "xenos renderer: a kept resolve's put-off encode could not be recorded";
    }
    u64 lo = ~0ull, hi = 0;
    for (auto it = memories.begin(); it != memories.end();) {
        const u32 base = it->first;
        gpu_memory &m = it->second;
        if (!m.kept || !(base < end && u64{base} + m.size > begin)) {
            ++it;
            continue;
        }
        if (!memory || !memory->ram || u64{base} + m.size > memory->ram_size) {
            if (error.empty()) error = "xenos renderer: a kept resolve's range is outside RAM";
        } else {
            vmaInvalidateAllocation(vk->allocator, m.bytes.allocation, 0, VK_WHOLE_SIZE);
            X::check_renderer_store(base, base + m.size, m.recorded, "a kept resolve's release");
            // XBOX360_STORE_CHECK: the bytes it changes on pages not trapped as kept, where RAM's
            // bytes may be newer than the copy's (the CPU's, since the copy captured or read them back).
            static const bool store_check = test_env("XBOX360_STORE_CHECK") != nullptr;
            const auto page_taken = [&](u32 copy, u32 at) {
                const std::lock_guard held(kept_lock);
                const auto k = kept_copies.find(copy);
                return k != kept_copies.end() && k->second.pages[(at >> 12) - (copy >> 12)].taken;
            };
            if (store_check && memory->kept_page) {
                const u8 *from = static_cast<const u8 *>(m.bytes.mapped);
                u32 changed = 0, pages = 0, first = 0, trapped = 0;
                for (u32 at = base & ~0xfffu; at < base + m.size; at += 0x1000) {
                    const u32 b = std::max(at, base), e = std::min(at + 0x1000, base + m.size);
                    if (memory->kept_page(memory->context, at) || page_taken(base, at)) {
                        ++trapped;
                        continue;
                    }
                    u32 here = 0;
                    for (u32 i = b; i < e; ++i) here += memory->ram[i] != from[i - base];
                    if (here && !changed) first = at;
                    changed += here, pages += here != 0;
                }
                static std::atomic<u32> lines{0};
                if (changed && lines.fetch_add(1) < 200)
                    std::fprintf(stderr, "[xenos store check] a kept resolve's release into %08x-%08x changes %u bytes on %u untrapped pages "
                                         "(first %08x; %u pages trapped)\n", base, base + m.size, changed, pages, first, trapped);
            }
            // The pages the CPU has back (take_back) are RAM's: the rest, a run of pages at a time. Its record goes with it,
            // under the lock: a page is taken before this copy or not at all.
            const std::lock_guard held(kept_lock);
            const auto record = kept_copies.find(base);
            const auto has_back = [&](u32 page) {
                return record != kept_copies.end() && record->second.pages[page - (base >> 12)].taken;
            };
            const u32 last = static_cast<u32>((u64{base} + m.size - 1) >> 12);
            for (u32 page = base >> 12; page <= last;) {
                if (has_back(page)) {
                    ++page;
                    continue;
                }
                u32 to = page + 1;
                while (to <= last && !has_back(to)) ++to;
                const u32 b = std::max(page << 12, base), e = static_cast<u32>(std::min<u64>(u64{to} << 12, u64{base} + m.size));
                std::memcpy(memory->ram + b, static_cast<const u8 *>(m.bytes.mapped) + (b - base), e - b);
                jsm::g_ram_write_log.note(memory->ram + b, e - b);
                kept_bytes_released += e - b;
                page = to;
            }
            if (record != kept_copies.end()) kept_copies.erase(record);
            ++kept_released;
        }
        lo = std::min<u64>(lo, base), hi = std::max<u64>(hi, u64{base} + m.size);
        census_read(base, base + m.size, census_reads_release);
        // (The newest batch in flight holds it until it retires, after every one before it.)
        if (in_flight &newest = slots[(next_slot + in_flight_most - 1) % in_flight_most]; newest.used) newest.made.buffers.push_back(m.bytes), m.bytes = {};
        else free_buffer(m.bytes);
        it = memories.erase(it);
    }
    if (hi > lo) out_begin = static_cast<u32>(lo), out_end = static_cast<u32>(std::min<u64>(hi, 0xffffffffu));
    return error.empty();
}

bool xenos_renderer::watch_oldest() {
    for (u32 i = 0; i < in_flight_most; ++i)
        if (const in_flight &slot = slots[(next_slot + i) % in_flight_most]; slot.used) {
            if (await_submitted(slot.handed, 0)) fences->watch(device, slot.fence);
            return true;
        }
    return false;
}

void xenos_renderer::complete_within(u64 timeout_ns) {
    for (u32 i = 0; i < in_flight_most; ++i) {
        in_flight &slot = slots[(next_slot + i) % in_flight_most];
        if (!slot.used) continue;
        const auto t0 = job_times::clock::now();
        if (await_submitted(slot.handed, timeout_ns)) {
            const u64 gone = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(job_times::clock::now() - t0).count());
            vkWaitForFences(device, 1, &slot.fence, VK_TRUE, timeout_ns > gone ? timeout_ns - gone : 0);
        }
        if (times.on) times.waited += job_times::ms(t0, job_times::clock::now());
        break;
    }
    complete(false);
}

void xenos_renderer::programs_found(std::vector<X::found_program> &&found, bool pass_done, u64 pass_ns, bool disc) {
    const auto now = std::chrono::steady_clock::now();
    const std::lock_guard guard(early.lock);
    if (pass_done) ++early.passes, early.busy_ns += pass_ns, early.most_ns = std::max(early.most_ns, pass_ns);
    for (const X::found_program &p : found)
        if (const u64 hash = X::shader_hash(p.pixel, p.words); early.known.emplace(hash, now).second) {
            early.pixel += p.pixel;
            static const bool dumps = test_env("XBOX360_FOUND_DUMP") != nullptr;
            if (dumps) early.found_words.emplace_back(p.pixel, p.words);
            if (p.pixel && early.asked.contains(hash))
                if (const auto m = std::ranges::find(early.misses, hash, &early_programs::missed_program::hash); m != early.misses.end())
                    m->found_after = std::chrono::duration<float>(now - m->at).count();
            if (!p.pixel) {
                if (auto vs = X::parse_shader(false, p.words); vs->parsed && vs->program.memory_export) {
                    early.exports.push_back(std::move(vs));
                    early.fresh.store(true, std::memory_order_release);
                } else if (open_layouts && vs->parsed && vs->layout.hash && early.forms_known.insert(vs->layout.hash).second) {
                    if (vs->layout.coarse) early.coarse[vs->layout.coarse].emplace_back(vs->layout.hash, vs->words);
                    early.forms_new.push_back(std::move(vs));
                    early.fresh.store(true, std::memory_order_release);
                }
                continue;
            }
            // (Three words an instruction, about: only those that may be long are parsed.)
            // With open_states every program's, and with general_first.
            const bool every = open_states || general_first;
            if (!general_mode() || (!every && p.words.size() < 2 * GENERAL_STEPS)) continue;
            const auto ps = X::parse_shader(true, p.words);
            if (!ps->parsed || (!every && !is_long(*ps))) continue;
            early.to_build.push_back({ps, std::min(16u, ((p.program_control >> 8) & 0x3f) + 1),
                                      (p.program_control >> 18) & 1 ? (p.context_misc >> 8) & 0xff : xenos_shader_generator::NO_PARAM_GEN,
                                      outputs_of(*ps), early.passes + 1, disc});
            if (open_states) early.all[early.to_build.back().outputs].push_back(early.to_build.back());
            early.fresh.store(true, std::memory_order_release);
            // (XBOX360_PIPELINE_TIMES=1)
            static const bool each = test_env("XBOX360_PIPELINE_TIMES") != nullptr;
            if (each) {
                char stamp[16];
                wall_stamp(stamp);
                std::fprintf(stderr, "[xenos found] %s ps %016llx, %zu steps, writes %x\n", stamp, static_cast<unsigned long long>(hash), ps->program.steps.size(), ps->program.colors);
            }
        }
}

void xenos_renderer::program_asked(const X::shader &s) {
    const std::lock_guard guard(early.lock);
    if (!early.asked.insert(s.hash).second) return;
    ++(s.pixel ? early.asked_pixel : early.asked_vertex);
    if (open_layouts && !s.pixel) {
        const bool known = s.layout.hash && early.forms_known.contains(s.layout.hash);
        if (s.layout.hash) ++early.forms_asked, early.forms_asked_known += known;
        if (!known || !s.layout.bound) early.forms_missed.push_back({s.hash, s.layout.hash, s.layout.bound ? nullptr : s.layout.why_not ? s.layout.why_not : "not parsed"});
    }
    const auto k = early.known.find(s.hash);
    if (k == early.known.end()) {
        if (s.pixel) {
            early.missed.store(true, std::memory_order_relaxed);
            early.misses.push_back({s.hash, static_cast<u32>(s.program.steps.size()), std::chrono::steady_clock::now()});
            static const bool explain = test_env("XBOX360_SCAN_MISSES") != nullptr;
            if (explain) early.to_explain.push_back({s.hash, s.words});
        }
        return;
    }
    if (!s.pixel) ++early.known_vertex;
    else early.ahead_s.push_back(std::chrono::duration<float>(std::chrono::steady_clock::now() - k->second).count());
}

// XBOX360_FOUND_DUMP=file (a test's; a game's code: under /tmp only): the programs found in memory, as notes/x360-interp-bench's
// vsmatch.py reads them (pixel or not, the words' count, the hash's halves; the words).
void xenos_renderer::dump_found() {
    const char *to = test_env("XBOX360_FOUND_DUMP");
    FILE *out = to ? std::fopen(to, "wb") : nullptr;
    if (!out) return;
    for (const auto &[pixel, words] : early.found_words) {
        const u64 hash = X::shader_hash(pixel, words);
        const u32 head[4] = {pixel ? 1u : 0u, static_cast<u32>(words.size()), static_cast<u32>(hash), static_cast<u32>(hash >> 32)};
        std::fwrite(head, 4, 4, out);
        std::fwrite(words.data(), 4, words.size(), out);
    }
    std::fclose(out);
}

void xenos_renderer::print_early() {
    const std::lock_guard guard(early.lock);
    if (!early.passes && early.forms_fitted) // (a replay: no pass over memory, the programs its draws bring alone)
        std::fprintf(stderr, "[xenos] %llu bound vertex programs took the module of one known with interpolators taken out\n", static_cast<unsigned long long>(early.forms_fitted));
    if (!early.passes) return;
    auto &a = early.ahead_s;
    std::ranges::sort(a);
    const auto at = [&](double q) { return a.empty() ? 0.f : a[static_cast<size_t>(q * static_cast<double>(a.size() - 1))]; };
    std::fprintf(stderr, "[xenos] programs found in the game's memory: %zu (%llu pixel) in %llu passes of %.0f ms each, %.0f at most; of %llu pixel programs "
                         "new to a draw here %zu were known, %.1f s before it at the median, %.1f at the 10th in a hundred; of %llu vertex programs %llu\n",
                 early.known.size(), static_cast<unsigned long long>(early.pixel), static_cast<unsigned long long>(early.passes),
                 static_cast<double>(early.busy_ns) / 1e6 / static_cast<double>(early.passes), static_cast<double>(early.most_ns) / 1e6,
                 static_cast<unsigned long long>(early.asked_pixel), a.size(), at(.5), at(.1), static_cast<unsigned long long>(early.asked_vertex),
                 static_cast<unsigned long long>(early.known_vertex));
    if (open_layouts)
        std::fprintf(stderr, "[xenos] vertex programs but for their layout: %zu found, %llu halves built ahead; of %llu new to a draw here %llu were known, %llu more as one known "
                             "with interpolators taken out\n", early.forms_known.size(), static_cast<unsigned long long>(early.forms_queued),
                     static_cast<unsigned long long>(early.forms_asked), static_cast<unsigned long long>(early.forms_asked_known), static_cast<unsigned long long>(early.forms_fitted));
    dump_found();
    for (const auto &m : early.forms_missed)
        std::fprintf(stderr, "[xenos] vertex program %016llx not built ahead: %s\n", static_cast<unsigned long long>(m.hash),
                     m.why ? m.why : early.forms_known.contains(m.form) ? "found after its draw" : "not found");
    if (early.looks)
        std::fprintf(stderr, "[xenos] %llu looks between the passes at the places they come at (%llu pages of 64 KB at the end), %.1f ms each, %.1f at most: %llu programs first seen there\n",
                     static_cast<unsigned long long>(early.looks), static_cast<unsigned long long>(early.looks_pages),
                     static_cast<double>(early.looks_ns) / 1e6 / static_cast<double>(early.looks), static_cast<double>(early.looks_most) / 1e6,
                     static_cast<unsigned long long>(early.looks_found));
    if (!early.misses.empty()) {
        std::string names;
        size_t later = 0;
        for (const auto &m : early.misses) {
            char one[64];
            std::snprintf(one, sizeof one, m.found_after < 0 ? " %016llx (%u steps)" : " %016llx (%u, +%.1f s)", static_cast<unsigned long long>(m.hash), m.steps, m.found_after);
            names += one, later += m.found_after >= 0;
        }
        std::fprintf(stderr, "[xenos] the %zu pixel programs a draw had before they were found, %zu of them found afterwards:%s\n", early.misses.size(), later, names.c_str());
    }
    if (early.queued && open_states)
        std::fprintf(stderr, "[xenos] found programs' open halves queued before a draw asked for them: %llu, for the %zu likeliest target sets of their number of outputs "
                             "(%llu for the likeliest, %llu for others of other samples, %llu of other formats alone; %zu not yet queued)\n",
                     static_cast<unsigned long long>(early.queued), SETS_AHEAD, static_cast<unsigned long long>(early.queued_in[0]),
                     static_cast<unsigned long long>(early.queued_in[1]), static_cast<unsigned long long>(early.queued_in[2]), open_wishes.size());
    else if (early.queued)
        std::fprintf(stderr, "[xenos] long programs built before a draw asked for them: %llu asked for, %zu waiting for a state to be drawn in, %llu taken by a draw as they were\n",
                     static_cast<unsigned long long>(early.queued), early.to_build.size(), static_cast<unsigned long long>(early.taken));
}

void xenos_renderer::unready_plan(const X::command_list &commands, std::vector<u8> &may_leave) {
    ++batches_drawn;
    if (!leave_out_unready) {
        // Off, it costs nothing; turned on, it knows a surface again after REMADE_TIMES resolves.
        if (!resolved_to.empty()) resolved_to.clear(), target_remade.clear();
        return;
    }
    // Bounded: a game that streams its surfaces' addresses would grow it (those of old batches are no use).
    if (resolved_to.size() > 4096) std::erase_if(resolved_to, [&](const auto &r) { return batches_drawn - r.second.batch > REMADE_WITHIN; });
    const auto target_of = [](const X::command_note &c) { return c.source == 4 ? (c.depth & 0xfff) | 0x10000 : c.colors[c.source & 3] & 0xfffu; };
    std::vector<u8> goes_to(commands.size(), 0);
    for (size_t n = 0; n < commands.size(); ++n) {
        const auto &c = commands.note(n);
        if (!c.copies) continue;
        remade &r = resolved_to[commands[n].reg(CTX::RB_COPY_DEST_BASE)];
        const bool often = r.times >= REMADE_TIMES && batches_drawn - r.batch <= REMADE_WITHIN;
        r.times = batches_drawn - r.batch <= REMADE_WITHIN ? r.times + 1 : 1;
        r.batch = batches_drawn;
        goes_to[n] = often;
        target_remade[target_of(c)] = often;
    }
    if (batches_drawn <= LEAVE_OUT_AFTER) return;
    may_leave.assign(commands.size(), 0);
    // From the end: each target's next resolve after a draw.
    std::unordered_map<u32, bool> next;
    const auto remade_target = [&](u32 target, bool unknown) {
        if (const auto f = next.find(target); f != next.end()) return f->second;
        const auto last = target_remade.find(target);
        return last == target_remade.end() ? unknown : last->second;
    };
    for (size_t n = commands.size(); n-- > 0;) {
        const auto &c = commands.note(n);
        if (c.what == X::render_command::kind::resolve) {
            if (c.copies) next[target_of(c)] = goes_to[n];
        } else if (c.draws()) {
            // (A depth target never resolved is this picture's own; a colour target never seen resolved is not known.)
            bool may = remade_target((c.depth & 0xfff) | 0x10000, true);
            for (u32 i = 0; i < 4 && may; ++i)
                if (c.targets >> i & 1) may = remade_target(c.colors[i] & 0xfff, false);
            may_leave[n] = may;
        }
    }
}

bool xenos_renderer::draw(X::command_list &commands, std::vector<X::ram_store> &stores, std::string &error) {
    render_jitter();
    stores.clear();
    // The device lost: nothing more is drawn (the machine stops at its next vertical blank: renderer_port::lost).
    if (vk->device_lost.load(std::memory_order_relaxed)) {
        error = "xenos renderer: " + vk->lost_message();
        return false;
    }
    if (!deferred_error.empty()) {
        error = std::move(deferred_error);
        deferred_error.clear();
        return false;
    }
    const auto t0 = job_times::clock::now();
    if (commands.size() > MAX_COMMANDS) {
        error = "xenos renderer: a batch of more commands than a batch holds";
        return false;
    }
    // A command's colour targets (each it uses: RB_COLOR_INFO, RB_COLOR1_INFO-RB_COLOR3_INFO) and
    // depth target (RB_DEPTH_INFO), made as tall as it needs, all alike.
    // (Most commands use the last one's: found once.)
    struct {
        u64 made{~u64{}};
        u32 surface{}, used{}, depth_info{}, rows{};
        std::array<u16, 4> infos{};
        colors color{};
        target *depth{};
    } last;
    const auto targets_of = [&](const X::command_note &c, colors &color, target *&depth) {
        const u32 pitch = c.surface & 0x3fff, msaa = (c.surface >> 16) & 3;
        const bool drawn = c.draws();
        const u32 rows = drawn && c.extent_y1 && (extent_use() & 1) ? std::min(c.rows, c.extent_y1) : c.rows;
        if (drawn && last.made == targets_made && last.surface == c.surface && last.used == c.targets && rows <= last.rows && !((last.depth_info ^ c.depth) & 0xfff) &&
            last.infos == c.colors) {
            color = last.color, depth = last.depth;
            depth->depth_format = (c.depth >> 16) & 1;
            return true;
        }
        color = {};
        u32 height = ~0u;
        for (u32 i = 0; i < 4; ++i) {
            if (!((c.targets >> i) & 1)) continue;
            // A resolve of an 8:8:8:8 gamma target reads its 8:8:8:8 alias: EDRAM's bytes, the linear values
            // a gamma target holds (gamma_as_linear) encoded on their way there (edram_sync), as a resolve
            // copies them (the 8:8:8:8 paths). (Xenia's notes have the chip's resolve of a gamma source decode
            // it to linear instead; the games seen so far re-alias their gamma targets as 8:8:8:8 to resolve.)
            const u32 base = c.colors[i] & 0xfff, format = c.colors[i] >> 12;
            const bool alias = c.what == X::render_command::kind::resolve && format == 1 && i == c.source;
            color[i] = target_for(false, base, pitch, msaa, alias ? 0 : format, rows, error);
            if (!color[i]) return false;
            height = std::min(height, color[i]->height);
        }
        depth = target_for(true, c.depth & 0xfff, pitch, msaa, 0, height, error);
        if (depth) depth->depth_format = (c.depth >> 16) & 1;
        if (drawn && depth) last = {targets_made, c.surface, c.targets, c.depth, rows, c.colors, color, depth};
        else last.made = ~u64{};
        return depth != nullptr;
    };
    // The draws counted for occlusion queries (render_command::count), whose writes stand beside the commands.
    std::vector<X::query_write> &zpd_writes = commands.queries;
    std::vector<std::pair<u64, u64>> encodes_wanted; // kind::encode's ranges, given theirs at the batch's end
    // What the batch holds, for those below who had each gone over the commands for it.
    u32 counted = 0, draws = 0, copying = 0;
    u64 retired_seen = 0;
    bool reads_exports = false;
    // The render targets first: making or growing one waits on its own submission.
    {
        size_t kept = 0;
        auto w = zpd_writes.begin();
        for (size_t n = 0; n < commands.size(); ++n) {
            for (; w != zpd_writes.end() && w->before <= n; ++w) w->before = static_cast<u32>(kept);
            const auto &c = commands.note(n);
            if (c.what == X::render_command::kind::encode) {
                encodes_wanted.emplace_back(commands[n].export_begin, u64{commands[n].export_begin} + commands[n].export_bytes);
                continue;
            }
            counted += c.count, draws += c.draws(), copying += c.copies;
            retired_seen = std::max(retired_seen, c.retired_seen);
            reads_exports |= c.reads_exports;
            colors color{};
            target *depth = nullptr;
            if (!targets_of(c, color, depth)) return false;
            if (kept != n) commands.swap_places(kept, n);
            ++kept;
        }
        for (; w != zpd_writes.end(); ++w) w->before = static_cast<u32>(kept);
        commands.cut(kept);
    }
    // The draws' new pipelines to the compile threads, the first draw's first.
    // (Those there already: known to the draws below, not looked for again.)
    // (Looked for beside this thread while the textures are, no pipeline made meanwhile: those not there are asked for after.)
    std::vector<VkPipeline> ahead(commands.size());
    struct beside_done {
        side_thread &beside;
        ~beside_done() { beside.wait(); }
    } beside_waited{beside};
    if (pack)
        beside.run([this, &commands, &ahead] {
            for (size_t n = 0; n < ahead.size(); ++n)
                if (std::as_const(commands).note(n).draws()) ahead[n] = pipeline_there(std::as_const(commands)[n]);
        });

    // The slot: free once the batch that used it last has retired.
    in_flight &slot = slots[next_slot];
    if (slot.used) retire(slot);
    if (!helpers) {
        const char *n = test_env("XBOX360_DECODE_THREADS");
        helpers = std::make_shared<texel_helpers>(n ? std::min<u32>(static_cast<u32>(std::strtoul(n, nullptr, 10)), 8) : std::thread::hardware_concurrency() >= 8 ? 2 : 0);
    }
    const auto t1 = job_times::clock::now();
    batch_resources &made = slot.made;
    // Textures this batch decoded into the cache: dropped again unless the batch completes.
    std::vector<u64> fresh_textures;
    bool batch_done = false;
    // Its further parts submitted so far (INTERP_BOUND); its interpreted draws' cost, in the part being recorded and in all.
    u32 parts = 0;
    u64 interp_cost = 0, interp_cost_all = 0, interp_cost_quads = 0;
    // XBOX360_OBJECTS_WAIT=1 (tests'): an object past the batch's bound waits for its halves like a quad.
    static const bool objects_wait = test_env("XBOX360_OBJECTS_WAIT") != nullptr;
    // What its draws may still wait for pipelines not to be left out (left_out_wait_ms).
    u32 left_wait_ms = left_out_wait_ms;
    std::vector<u8> may_leave;
    note_scene(commands);
    machine_draws = true;
    build_ahead();
    unready_plan(commands, may_leave);
    // On a failure before the submission: what the batch made, freed now.
    const auto release = [&] {
        drop_batch();
        // (Its parts submitted draw from it: done first.)
        if (parts) queue_idle();
        helpers->finish(); // they write into what is freed here
        for (VkImageView v : made.views) destroy_view(v);
        made.views.clear();
        for (VkFramebuffer f : made.framebuffers) vkDestroyFramebuffer(device, f, nullptr);
        made.framebuffers.clear();
        for (auto &b : made.buffers) free_buffer(b);
        free_slices(made);
        for (auto &i : made.images) free_image(i);
        made.buffers.clear();
        made.images.clear();
        if (!batch_done)
            for (u64 key : fresh_textures)
                if (auto it = texture_cache.find(key); it != texture_cache.end()) {
                    texture_cache_bytes -= it->second.bytes;
                    free_image(it->second.img);
                    texture_cache.erase(it);
                }
    };
    ++batch_number;
    vkResetDescriptorPool(device, slot.pool, 0);
    VkCommandBuffer cb = begin_batch(slot);
    if (full_barriers()) {
        VkMemoryBarrier all{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &all, 0, nullptr, 0, nullptr);
    }
    recording_makeup.fill(0);
    // The batch's occlusion queries: a pool as large as it needs (the slot's batch before it retired).
    slot.zpd.clear();
    if (counted > slot.samples_capacity) {
        if (slot.samples) vkDestroyQueryPool(device, slot.samples, nullptr);
        slot.samples = VK_NULL_HANDLE;
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_OCCLUSION;
        qi.queryCount = std::max({counted, slot.samples_capacity * 2, 64u});
        slot.samples_capacity = vkCreateQueryPool(device, &qi, nullptr, &slot.samples) == VK_SUCCESS ? qi.queryCount : 0;
        if (!slot.samples_capacity) report_unmodelled("xenos renderer", "an occlusion query pool could not be made: the batch's queries end visible");
    }
    if (counted && slot.samples) vkCmdResetQueryPool(cb, slot.samples, 0, std::min(counted, slot.samples_capacity));
    u32 next_query = 0;
    u32 samples_known = 0, samples_kind = 0; // the draw's, where it is a clear whose count is checked (XBOX360_COUNTED_FILLS=2): its MSAA mode, bit 2 cut by the scissor
    size_t next_write = 0;
    // The query writes before command n (all of them past the last), in order with its query.
    const auto writes_before = [&](size_t n) {
        for (; next_write < zpd_writes.size() && zpd_writes[next_write].before <= n; ++next_write) {
            const X::query_write &w = zpd_writes[next_write];
            slot.zpd.push_back({true, 0, w.at, w.endian, w.extra, w.frame, w.compare, w.earlier, w.was, {}});
        }
    };
    if (times.on && !slot.queries) {
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = times.phases ? PHASE_QUERIES + 2 : MAX_COMMANDS + 2;
        vkCreateQueryPool(device, &qi, nullptr, &slot.queries);
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(vk->phys, &props);
        times.period = props.limits.timestampPeriod;
    }
    const VkQueryPool queries = slot.queries;
    if (queries) {
        vkCmdResetQueryPool(cb, queries, 0, times.phases ? PHASE_QUERIES + 2 : static_cast<u32>(commands.size()) + 2);
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queries, 0);
    }
    phase_cb = cb;
    phase_pool = times.phases ? queries : VK_NULL_HANDLE;
    recording_pool = slot.pool;
    recording_made = &made;
    phase_notes.clear();
    phase_now = {};

    // Textures: each draw's, untiled into an image before the passes.
    struct bound_textures {
        std::array<VkDescriptorImageInfo, TEXTURE_BINDINGS> images; // (`used` of them; a memory export's all)
        std::array<u32, 32> binding;
        u32 used;
    };
    const std::unique_ptr<bound_textures[]> textures(new bound_textures[commands.size()]); // (each set as its command is come to)
    // The batch's texture sets, by what they hold.
    struct texture_set {
        std::array<VkDescriptorImageInfo, TEXTURE_BINDINGS> images;
        u32 used;
        VkDescriptorSet set;
    };
    std::vector<texture_set> texture_sets;
    // Each set's index there, by a hash of what it holds (each draw had looked through them all, newest first, for one
    // holding its textures: ~3% of the render worker's thread in Red Dead Redemption's town).
    std::unordered_map<u64, size_t> texture_set_at;
    texture_set_at.rehash(256);
    // The draws' constants blocks, BLOCK_STRIDE apart in one buffer for the batch's draws (each draw's had been a buffer
    // of its own), bound by a dynamic offset; and the draws' sets (the vertex buffer, the constants' buffer) kept by that
    // pair, so a draw whose vertices are a kept buffer an earlier draw bound binds that draw's set (each draw had allocated
    // and written its own: ~6% of the render worker's thread in Red Dead Redemption's town, MoltenVK's). The buffer's
    // blocks a power of two (the buffer pool's sizes), at least the batch's draws.
    const u32 chunk_blocks = std::bit_ceil(std::max<u32>(1, draws));
    buffer constants_chunk{};
    u32 chunk_used = chunk_blocks;
    struct draw_set {
        VkBuffer vertices{}, constants{};
        VkDescriptorSet set{};
    };
    std::unordered_map<u64, draw_set> draw_sets;
    draw_sets.rehash(256);
    const auto images_key = [](const std::array<VkDescriptorImageInfo, TEXTURE_BINDINGS> &images, u32 used) {
        u64 words[3 * TEXTURE_BINDINGS];
        for (u32 i = 0; i < used; ++i) {
            words[3 * i] = reinterpret_cast<u64>(images[i].sampler);
            words[3 * i + 1] = reinterpret_cast<u64>(images[i].imageView);
            words[3 * i + 2] = images[i].imageLayout;
        }
        return XXH3_64bits_withSeed(words, 24 * size_t{used}, used);
    };
    VkSampler dummy_sampler = vk->sampler_nearest;
    // The textures the command processor dropped with a command, once that command's are bound
    // (a later one naming the key again brought its bytes): freed when the batch retires.
    const auto drop = [&](const X::render_command &c) {
        for (u64 key : c.rare().drop_textures)
            if (const auto it = texture_cache.find(key); it != texture_cache.end()) {
                texture_cache_bytes -= it->second.bytes;
                made.images.push_back(it->second.img);
                texture_cache.erase(it);
            }
    };
    // The pictures this batch's resolves keep, made in command order as the draws are bound below
    // (a draw after a resolve in the same batch may read its picture, one before it the picture
    // before). Each resolve's own (resolve_pictures, by command): two resolves at one address of
    // different sizes in one batch each write their own, and a draw between them reads the first's.
    // (They had all been made first, the last one's replacing the others: a draw between them bound
    // the last's picture, before any copy into it, and the command loop made the pictures anew, so
    // nothing ever wrote the one it bound: Deus Ex's full-screen colour flashes, 2026-12-12.)
    struct resolve_picture {
        VkImage img{};
        bool fresh{};
        VkImageView view{};
        VkFormat format{};
        VkImage whole{}; // its surface's, where it is a strip of one (render_command::strip_of)
        u32 at{}, x{}, y{}; // the picture's address (pictures), and where the resolve's destination begins in it: past its origin for a strip_only
    };
    std::vector<resolve_picture> resolve_pictures(commands.size());
    // The textures read from a resolve destination's GPU copy (texture_pending): each decoded there
    // from the copy as this batch's resolves before the first draw that binds it leave it. Found by
    // walking the copies through the batch as the command loop will change them (encode_resolve):
    // the newest copy holding the texture's address is the pending one. Decoded as soon as that copy
    // is final for the draw, right after the resolve that last wrote it (or before the batch's first
    // command): where no render pass is open, so none is broken for it.
    struct pending_decode {
        image img;
        // A linked texture cut from its picture (crop_from), crop_w x crop_h from the origin, into img: no decode.
        VkImage crop_from{};
        u32 crop_w{}, crop_h{};
        // An earlier decode of the same texture brought up to date: `parts` of it alone, its image already shader-readable.
        bool again{};
        std::vector<VkRect2D> parts;
        buffer texels;
        bool direct{}; // written into the image by the compute pass itself (direct_decodes), no staging buffer
        // Planned right after a resolve that is taken to write the image itself (`done` then); where it does not, decoded here.
        bool by_resolve{}, done{};
        u32 at_x{}, at_y{}; // the resolve's destination's origin in it
        VkImageView words{}; // (cached_decode::words, where it holds the bytes' words as they are)
        u32 base{};
        u64 written{};
        untile_push push{};
        u32 rows{};
        // A texture running past its copy's pending range, or over several copies
        // (texture_overlay_begin): its captured bytes, each copy's [from, + bytes) laid over them at
        // `to` (the newest last); decoded from these.
        buffer seed;
        struct lay {
            u32 base{}, from{}, to{}, bytes{};
            u64 written{};
        };
        std::vector<lay> lays;
    };
    std::vector<std::vector<pending_decode>> decodes(commands.size() + 1); // (the last: after the last command)
    struct walked_memory {
        u32 size{};
        u64 written{};
        size_t made_at = SIZE_MAX; // the resolve of this batch that last wrote it
    };
    std::map<u32, walked_memory> walked;
    // (walked_reach: the largest copy's size, never less than any in `walked`: a copy holding an address begins within
    // that of it, so a search for one walks back from the address only so far.)
    u64 walked_reach = 0;
    for (const auto &[base, m] : memories) walked[base] = {m.size, m.written}, walked_reach = std::max<u64>(walked_reach, m.size);
    // The newest copy holding an address, as last found, until `walked` next changes (walked_version): the same pending
    // textures are looked for by draw after draw between resolves.
    struct walked_hit {
        u32 from{};
        u64 version = ~0ull;
        const walked_memory *home{};
        u32 base{};
    };
    std::array<walked_hit, 64> walked_hits{};
    u64 walked_version = 0;
    u64 walked_writes = memory_writes;
    std::vector<std::pair<u32, walked_memory>> walked_joined;
    // Decoded already this batch: by the copy, its write, the address and the layout.
    std::map<std::tuple<u32, u64, u32, u64>, std::pair<VkImageView, VkFormat>> decoded;
    // The last resolve of this batch into each picture so far (a linked texture cut from it after that), and the cuts
    // made: by the picture's address, the texture's view word and the resolve it follows.
    std::unordered_map<u32, size_t> picture_at;
    std::map<std::tuple<u32, u32, size_t>, VkImageView> crops;
    // XBOX360_PARTIAL_DECODES=0: a kept decode written over in part is made anew whole, as before.
    static const bool partial_decodes = !(test_env("XBOX360_PARTIAL_DECODES") && test_env("XBOX360_PARTIAL_DECODES")[0] == '0');
    // The decodes kept from earlier batches: those whose copy has been written again (or is gone) dropped, then the
    // least recently used past the budget, freed with this batch.
    if (!decode_cache.empty()) {
        for (auto it = decode_cache.begin(); it != decode_cache.end();) {
            const auto m = memories.find(std::get<0>(it->first));
            static const bool range_keys = [] {
                const char *v = test_env("XBOX360_RANGE_KEYS");
                return !v || v[0] != '0';
            }();
            // (Only the writes since it was last looked at: every batch looks at every decode kept.)
            bool written = false;
            if (range_keys) {
                cached_decode &d = it->second;
                const u64 made_at = std::get<1>(it->first);
                const size_t fresh = static_cast<size_t>(std::min<u64>(range_writes_ever - d.looked, range_writes.size()));
                for (auto w = range_writes.end() - static_cast<std::ptrdiff_t>(fresh); w != range_writes.end() && !written; ++w)
                    written = w->begin < d.end && w->end > d.begin && w->serial > made_at;
                written |= range_floor > made_at;
                d.looked = range_writes_ever;
            }
            // (One written over is kept while it is read now and then: brought up to date in part when next read.)
            it->second.stale |= written;
            const bool updatable = partial_decodes && (it->second.img.usage & VK_IMAGE_USAGE_STORAGE_BIT) && batch_number - it->second.used <= 64;
            if (m == memories.end() || (range_keys ? it->second.stale && !updatable : m->second.written != std::get<1>(it->first))) {
                let_go_decoded(it->second, made);
                decode_cache_bytes -= it->second.bytes;
                it = decode_cache.erase(it);
            } else {
                ++it;
            }
        }
        while (decode_cache_bytes > decode_cache_budget && !decode_cache.empty()) {
            auto oldest = decode_cache.begin();
            for (auto it = decode_cache.begin(); it != decode_cache.end(); ++it)
                if (it->second.used < oldest->second.used) oldest = it;
            let_go_decoded(oldest->second, made);
            decode_cache_bytes -= oldest->second.bytes;
            decode_cache.erase(oldest);
        }
    }
    // Whether a kept resolve's bytes are never read: the very next command, another kept resolve, writes the same texels of the same
    // surface, and no texture is decoded from the copies between the two. (Far Cry 3 resolves its 7e3 scene into 2:10:10:10 by value and,
    // at once, by its bits, into one address.) XBOX360_DEAD_RESOLVES=0: converted.
    const auto overwritten_next = [&](size_t n) {
        static const bool on = !(test_env("XBOX360_DEAD_RESOLVES") && test_env("XBOX360_DEAD_RESOLVES")[0] == '0');
        if (!on || n + 1 >= commands.size() || !decodes[n + 1].empty()) return false;
        const auto &a = commands[n], &b = commands[n + 1];
        const u32 info = a.reg(CTX::RB_COPY_DEST_INFO), next = b.reg(CTX::RB_COPY_DEST_INFO);
        const u32 pitch = a.reg(CTX::RB_COPY_DEST_PITCH);
        return b.what == X::render_command::kind::resolve && a.copy && b.copy && a.keep && b.keep && a.gpu_memory && b.gpu_memory && !a.keep_picture && !b.traced &&
               a.reg(CTX::RB_COPY_DEST_BASE) == b.reg(CTX::RB_COPY_DEST_BASE) && !((pitch ^ b.reg(CTX::RB_COPY_DEST_PITCH)) & 0x3fff) && !((info | next) & 8) &&
               X::texel_bytes_log2((info >> 7) & 0x3f) == X::texel_bytes_log2((next >> 7) & 0x3f) && a.rect_x >= b.rect_x && a.rect_y >= b.rect_y &&
               a.rect_x + a.rect_w <= b.rect_x + b.rect_w && a.rect_y + a.rect_h <= b.rect_y + b.rect_h && a.dest_extent <= b.dest_extent;
    };
    const auto tr0 = job_times::clock::now();
    for (size_t n = 0; n < commands.size(); ++n) {
        auto &bound = textures[n];
        bound.used = 0;
        bound.binding.fill(0);
        const auto &c = commands[n];
        const auto &note = commands.note(n);
        const auto what = note.what;
        commands.look_ahead_textures(n);
        if (what == X::render_command::kind::memory_export) bound.images.fill({dummy_sampler, dummy_texture.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
        if (note.drops)
            for (const auto &[from, to] : c.rare().drop_kept)
                if (std::erase_if(walked, [&](const auto &w) { return w.first >= from && u64{w.first} + w.second.size <= to; })) ++walked_version;
        if (note.copies && c.gpu_memory && !c.memory.empty()) {
            ++walked_version;
            // The image of the texture its destination was last decoded for, where a draw read that since a resolve last wrote it: this
            // one may write it itself (by_resolve). A texture of the same surface, its pitch, texel size and byte order, tiled, 2D,
            // the rectangle within it, from a target of more bits a component than 8 (the others' textures are linked to pictures).
            // More than one there (another exponent or signs): none, the bytes serve them all.
            // A depth resolve's is an 8:8:8:8 texture, its words as they are; it may write a strip of it (render_command::strip_of).
            auto written_too = decode_cache.end();
            u32 surface = c.memory[0].address, surface_x = 0, surface_y = 0; // the texture's address, and the destination's origin in it
            u64 version_before = 0;
            if (decoded_resolves && partial_decodes && (c.keep_picture == c.depth_resolve()) && !c.traced && c.rare().taken_pages.empty() && !overwritten_next(n)) {
                const u32 dest = c.reg(CTX::RB_COPY_DEST_BASE), info = c.reg(CTX::RB_COPY_DEST_INFO), to = (info >> 7) & 0x3f;
                const u32 from = c.depth_resolve() ? 0 : (c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf;
                const u32 pitch = ((c.reg(CTX::RB_COPY_DEST_PITCH) & 0x3fff) + 31) & ~31u, log2 = X::texel_bytes_log2(to);
                if (c.depth_resolve() && c.strip_of) surface = c.strip_of - 1, surface_x = c.strip_x, surface_y = c.strip_y;
                // (One 32-bit float, 0xe, goes by the bytes: no game at hand resolves one so, and it has not been seen right.)
                if ((c.depth_resolve() || (from >= 2 && from <= 7) || from == 0xc || from == 0xf) && log2 >= 2 && !(info & 8) && dest == c.memory[0].address) {
                    u32 found = 0;
                    for (auto it = decode_cache.begin(); it != decode_cache.end(); ++it) {
                        const cached_decode &d = it->second;
                        if (std::get<2>(it->first) != surface || !d.read || !d.form.flat || d.form.pitch != pitch || d.form.texel_log2 != log2 || d.form.endian != (info & 3) ||
                            surface_x + c.rect_x + c.rect_w > d.form.width || surface_y + c.rect_y + c.rect_h > d.form.height ||
                            (c.depth_resolve() && (d.form.kind || d.form.image_format)))
                            continue;
                        ++found, written_too = it;
                    }
                    if (found > 1) ++textures_twice, written_too = decode_cache.end();
                    if (written_too != decode_cache.end()) version_before = range_version(written_too->second.begin, written_too->second.end);
                }
            }
            const auto [lo, hi] = place_resolve(walked, c.memory[0].address, c.dest_extent, c.chain, walked_joined);
            walked[static_cast<u32>(lo)] = {static_cast<u32>(hi - lo), ++walked_writes, n};
            walked_reach = std::max<u64>(walked_reach, hi - lo);
            // Its write over the copy: its own range where it goes on in place, else the whole copy (made from the
            // captured bytes and the joined copies').
            const bool in_place = c.chain && walked_joined.size() == 1 && walked_joined[0].first == lo && walked_joined[0].second.size == hi - lo;
            if (in_place) {
                range_write w{.begin = c.memory[0].address, .end = c.memory[0].address + c.dest_extent, .serial = walked_writes};
                // (Not where pages the CPU had taken back go in with it, nor into a 3D texture's slice.)
                if (const u32 info = c.reg(CTX::RB_COPY_DEST_INFO); c.rare().taken_pages.empty() && !(info & 8)) {
                    w.pitch = ((c.reg(CTX::RB_COPY_DEST_PITCH) & 0x3fff) + 31) & ~31u, w.texel_log2 = X::texel_bytes_log2((info >> 7) & 0x3f);
                    w.x = c.rect_x, w.y = c.rect_y, w.w = c.rect_w, w.h = c.rect_h;
                }
                note_range_write(w);
            } else note_range_write({.begin = static_cast<u32>(lo), .end = static_cast<u32>(std::min<u64>(hi, 0xffffffffu)), .serial = walked_writes});
            // Up to date but for this resolve's own texels, or all of it written, by this one or by strips one after another with nothing
            // else written over it between them: its key is this write's. Else a strip from its origin begins one: the image has those
            // texels, the entry stays as old as it was.
            if (written_too != decode_cache.end() && static_cast<u32>(lo) <= surface) {
                cached_decode &old = written_too->second;
                const auto f = old.form;
                const VkRect2D own{{static_cast<i32>(surface_x + c.rect_x), static_cast<i32>(surface_y + c.rect_y)}, {c.rect_w, c.rect_h}};
                const auto whole = [&](const VkRect2D &r) { return !r.offset.x && !r.offset.y && r.extent.width == f.width && r.extent.height == f.height; };
                bool current = whole(own) || (in_place && std::get<1>(written_too->first) == version_before), part = false;
                if (!current) {
                    VkRect2D filled = own;
                    if (in_place && old.filled_at && old.filled_at == version_before) {
                        // (From the origin, and this one goes on at its right or lower edge.)
                        const VkExtent2D done = old.filled.extent;
                        if (!own.offset.y && own.offset.x == static_cast<i32>(done.width) && own.extent.height == done.height)
                            filled = {{0, 0}, {done.width + own.extent.width, done.height}}, part = true;
                        else if (!own.offset.x && own.offset.y == static_cast<i32>(done.height) && own.extent.width == done.width)
                            filled = {{0, 0}, {done.width, done.height + own.extent.height}}, part = true;
                    }
                    if (!part && !own.offset.x && !own.offset.y && old.begun < 2) part = true, ++old.begun;
                    current = part && whole(filled);
                    if (part && !current) old.filled = filled, old.filled_at = range_version(old.begin, old.end), old.used = batch_number;
                    else old.filled_at = 0;
                }
                current &= u64{old.end} <= hi;
                if (current || part) {
                    // Its image as whole numbers, where its texels are the bytes' words (floats).
                    if (const VkFormat as = words_format(old.img.format); as != VK_FORMAT_UNDEFINED && !old.words && (f.kind == 4 || (f.kind == 0 && f.image_format == 1))) {
                        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                        vi.image = old.img.handle, vi.viewType = VK_IMAGE_VIEW_TYPE_2D, vi.format = as;
                        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                        if (vkCreateImageView(device, &vi, nullptr, &old.words) != VK_SUCCESS) old.words = VK_NULL_HANDLE;
                    }
                    const VkImageView words = old.words;
                    image img = old.img;
                    if (current) {
                        auto node = decode_cache.extract(written_too);
                        std::get<0>(node.key()) = static_cast<u32>(lo);
                        std::get<1>(node.key()) = range_version(node.mapped().begin, node.mapped().end);
                        cached_decode &kept = decode_cache.insert(std::move(node)).position->second;
                        kept.used = batch_number, kept.looked = range_writes_ever, kept.stale = false, kept.read = false;
                        kept.filled_at = 0, kept.begun = 0;
                    }
                    pending_decode d;
                    d.img = img;
                    d.direct = d.again = d.by_resolve = true;
                    d.base = static_cast<u32>(lo), d.written = walked_writes, d.rows = f.height;
                    d.push = {surface - static_cast<u32>(lo), f.width, f.height, f.pitch, 1, 0, 1, f.endian, f.kind, f.texel_log2, f.signs, static_cast<u32>(hi - lo), f.scale,
                              f.image_format, 0, 0};
                    d.parts.assign(1, own);
                    d.at_x = surface_x, d.at_y = surface_y, d.words = words;
                    decodes[n + 1].push_back(std::move(d));
                }
            }
        }
        if (what == X::render_command::kind::memory_export && c.keep) {
            ++walked_version;
            const auto [lo, hi] = place_resolve(walked, c.export_begin, c.export_bytes, true, walked_joined);
            walked[static_cast<u32>(lo)] = {static_cast<u32>(hi - lo), ++walked_writes, n};
            walked_reach = std::max<u64>(walked_reach, hi - lo);
            const bool in_place = walked_joined.size() == 1 && walked_joined[0].first == lo && walked_joined[0].second.size == hi - lo;
            note_range_write({.begin = in_place ? c.export_begin : static_cast<u32>(lo),
                              .end = in_place ? c.export_begin + c.export_bytes : static_cast<u32>(std::min<u64>(hi, 0xffffffffu)), .serial = walked_writes});
        }
        // (A memory export's that takes over the copies within its destination: run_export frees them.)
        if (note.drops && !c.rare().export_over.empty() &&
            std::erase_if(walked, [&](const auto &w) { return w.first >= c.export_begin && u64{w.first} + w.second.size <= u64{c.export_begin} + c.export_bytes; }))
            ++walked_version;
        // (And cuts off one that ends within it.)
        if (note.drops && !c.rare().export_over.empty())
            for (auto &[b, w] : walked)
                if (export_cuts(c, b, w.size)) w.size = c.export_begin - b, ++walked_version;
        if (note.copies && c.keep_picture && c.strip_only) {
            // Into its surface's picture, at its place there. None that fits (not expected: said): no picture, its bytes from the target.
            const bool depth = c.depth_resolve();
            const u32 sf = depth ? 0 : (c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf;
            const bool swap = !depth && ((c.reg(CTX::RB_COPY_DEST_INFO) >> 24) & 1);
            const auto whole = pictures.find(c.strip_of - 1);
            if (whole != pictures.end() && whole->second.written && whole->second.swap == swap && whole->second.storage == depth &&
                whole->second.img.format == (depth ? VK_FORMAT_R32_SFLOAT : color_format(sf == 1 ? 0 : sf)) &&
                c.strip_x + c.rect_x + c.rect_w <= whole->second.img.width && c.strip_y + c.rect_y + c.rect_h <= whole->second.img.height) {
                resolve_pictures[n] = {whole->second.img.handle, false, whole->second.img.view, whole->second.img.format, VK_NULL_HANDLE, c.strip_of - 1, c.strip_x, c.strip_y};
                picture_at[c.strip_of - 1] = n;
                ++strips_alone;
            } else {
                report_unmodelled("xenos renderer", "a strip's resolve with no picture of its surface: the surface's shows the pixels before");
                ++strips_unplaced;
            }
            // (One of its own from before: its pixels are not its destination's any more.)
            if (const auto own = pictures.find(c.reg(CTX::RB_COPY_DEST_BASE)); own != pictures.end()) let_go_picture(own->second, made), pictures.erase(own);
        } else if (note.copies && c.keep_picture) {
            const u32 dest = c.reg(CTX::RB_COPY_DEST_BASE);
            const u32 surface = c.reg(CTX::RB_COPY_DEST_PITCH);
            // (A depth resolve's: one float a texel, its red and blue swap in the values its conversion writes.)
            const bool depth = c.depth_resolve();
            const u32 sf = depth ? 0 : (c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf;
            const bool swap = !depth && ((c.reg(CTX::RB_COPY_DEST_INFO) >> 24) & 1);
            // One made again for its usage alone (view_dests) keeps its pixels: this resolve may write a part of them, and the
            // command processor counts on the parts resolved before (pending_surface::rects).
            const bool by_view = !depth && view_dests.contains(dest);
            const auto before = pictures.find(dest);
            const image old = by_view && before != pictures.end() && before->second.written && !before->second.by_view && !before->second.storage && before->second.swap == swap
                                  ? before->second.img : image{};
            if (!picture_for(dest, surface & 0x3fff, (surface >> 16) & 0x3fff, depth ? VK_FORMAT_R32_SFLOAT : color_format(sf == 1 ? 0 : sf), swap, made, depth, by_view)) {
                error = "xenos renderer: a resolve's picture could not be made";
                release();
                vkEndCommandBuffer(cb);
                return false;
            }
            picture &kept = pictures[dest];
            if (old.handle && kept.img.handle != old.handle && kept.img.width == old.width && kept.img.height == old.height && kept.img.format == old.format) {
                image_barrier(cb, old.handle, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_ACCESS_TRANSFER_READ_BIT, SAMPLING_STAGES | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                image_barrier(cb, kept.img.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                const VkImageCopy region{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {old.width, old.height, 1}};
                vkCmdCopyImage(cb, old.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, kept.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                // (The old one may be read yet: by this batch's draws before the resolve, by an encode put off.)
                image_barrier(cb, old.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
                              VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, SAMPLING_STAGES);
                image_barrier(cb, kept.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, SAMPLING_STAGES);
                kept.written = true;
            }
            picture_at[dest] = n;
            resolve_pictures[n] = {kept.img.handle, !kept.written, kept.img.view, kept.img.format, VK_NULL_HANDLE, dest, 0, 0};
            kept.written = true;
            kept.swap = swap;
            if (c.strip_of) {
                const auto whole = pictures.find(c.strip_of - 1);
                if (whole != pictures.end() && whole->second.written && whole->second.swap == swap && whole->second.img.format == kept.img.format &&
                    c.strip_x + c.rect_x + c.rect_w <= whole->second.img.width && c.strip_y + c.rect_y + c.rect_h <= whole->second.img.height) {
                    resolve_pictures[n].whole = whole->second.img.handle;
                    picture_at[c.strip_of - 1] = n;
                } else {
                    report_unmodelled("xenos renderer", "a strip's resolve with no picture of its surface: the surface's shows the pixels before");
                }
            }
        }
        const bool export_textured = what == X::render_command::kind::memory_export && std::ranges::any_of(c.vs->program.steps, [](const auto &st) {
            return st.what == X::UCODE::step::kind::texture_fetch;
        });
        if (what != X::render_command::kind::draw && !export_textured) {
            if (note.drops) drop(c);
            continue;
        }
        u32 &used = bound.used;
        // The view a slot was bound, in the order its fetch constant gives, where the shader leaves that to it.
        const auto in_order = [&](u32 slot, u32 at) {
            const u32 *w = &c.fetch[6 * slot];
            bound.images[at].imageView = ordered_view(bound.images[at].imageView, fetch_order(w));
            return at;
        };
        // Two rounds: the slots with bytes (and links) first, then those that only name a key, which
        // may be one an earlier slot of this draw brought.
        for (u32 round = 0, left = c.texture_slots; round < 2; left = left ? left : ++round < 2 ? c.texture_slots : 0) {
            if (!left) break;
            const u32 slot = static_cast<u32>(std::countr_zero(left));
            left &= left - 1;
            const bool key_only = c.textures[slot] < 0 && c.texture_keys[slot] && !c.texture_links[slot];
            if (key_only != (round == 1)) continue;
            if (c.texture_pending[slot] && used < TEXTURE_BINDINGS) {
                // Its bytes in a pending resolve's destination: decoded from the GPU copy (as the
                // bytes path below decodes them from RAM).
                const u32 address = c.texture_pending[slot] - 1;
                const bool overlay = c.texture_overlay_end[slot] > c.texture_overlay_begin[slot] && c.textures[slot] >= 0;
                // Gathered: its parts in the copies, the bytes captured those between them.
                const auto part_first = std::ranges::find(c.gathered, slot, &X::command_slots::gathered_part::slot);
                const auto part_last = std::find_if(part_first, c.gathered.end(), [&](const auto &p) { return p.slot != slot; });
                const bool gathered = overlay && part_first != part_last;
                const u32 from = gathered ? part_first->begin : overlay ? c.texture_overlay_begin[slot] : address;
                const walked_memory *home = nullptr;
                u32 home_base = 0;
                // The newest copy holding `from`: back from the first that begins past it, as far as one could reach it (every
                // copy from the first had been walked for each such texture of each draw: 6.5% of the render worker's
                // thread in Red Dead Redemption's town).
                walked_hit &hit = walked_hits[(from ^ from >> 12) & 63];
                if (hit.version == walked_version && hit.from == from) {
                    home = hit.home, home_base = hit.base;
                } else {
                    for (auto it = walked.upper_bound(from); it != walked.begin();) {
                        --it;
                        const auto &[b, m] = *it;
                        if (u64{b} + walked_reach <= from) break;
                        if (u64{from} < u64{b} + m.size && (!home || m.written > home->written)) home = &m, home_base = b;
                    }
                    hit = {from, walked_version, home, home_base};
                }
                if (!home) {
                    report_unmodelled("xenos renderer", "a texture read from a resolve's GPU copy the renderer does not hold: black", address);
                    continue;
                }
                const u32 *f = &c.fetch[6 * slot];
                // Its shape, as the bytes path finds it.
                const bool volume = ((f[5] >> 9) & 3) == 2;
                const u32 pitch = ((f[0] >> 22) & 0x1ff) * 32;
                const u32 width = volume ? (f[2] & 0x7ff) + 1 : (f[2] & 0x1fff) + 1;
                const u32 height = volume ? ((f[2] >> 11) & 0x7ff) + 1 : ((f[2] >> 13) & 0x1fff) + 1;
                const bool tiled = f[0] >> 31;
                const bool cube = ((f[5] >> 9) & 3) == 3;
                const bool stacked = ((f[5] >> 9) & 3) == 1 && ((f[1] >> 10) & 1);
                const u32 faces = cube ? 6 : volume ? ((f[2] >> 22) & 0x3ff) + 1 : stacked ? ((f[2] >> 26) & 0x3f) + 1 : 1, rows = height * faces;
                const u32 stride = faces <= 1 ? 0 : volume ? X::volume_stride(f[1] & 0x3f, pitch, height, tiled)
                                                           : X::slice_stride(f[1] & 0x3f, pitch, height, tiled);
                const u32 tf = f[1] & 0x3f, texel_log2 = X::texel_bytes_log2(tf);
                const bool ten = X::texture_ten_words(f);
                const VkFormat words16 = sixteen_words(f);
                const int kind = ten ? 0 : words16 ? 4 : X::texture_gpu_kind(tf);
                // A tiled 3D texture of 32-bit texels in 32x32 slices: its texels by the 3D layout (xenos_untile.comp
                // tiled 2; xenos_tiling.h tiled_offset_3d_32), as the bytes path retiles it. Rise of the Tomb Raider's
                // colour-grading LUT, decoded from its resolves' GPU copy: read slice by slice as 2D, it came out
                // scrambled and the menus green.
                const bool volume3d = volume && tiled && texel_log2 == 2 && !X::texture_compressed(tf) && pitch == 32 && width <= 32 && height <= 32;
                const bool float_vector = X::texture_float_vector(tf), normalised16 = X::texture_normalised16(tf),
                           packed10 = X::texture_packed_word(tf) && !ten;
                const VkFormat host = ten ? PACKED10_FORMAT : words16 ? words16 : X::texture_as16(tf) ? as16_format() : tf == X::TF_16 ? VK_FORMAT_R32_SFLOAT : tf == X::TF_16_16 ? VK_FORMAT_R32G32_SFLOAT
                                      : tf == X::TF_16_16_16_16 || packed10 ? VK_FORMAT_R32G32B32A32_SFLOAT
                                      : X::texture_half_single(tf)     ? VK_FORMAT_R32_SFLOAT
                                      : tf == X::TF_16_16_FLOAT || tf == X::TF_16_16_EXPAND ? VK_FORMAT_R16G16_SFLOAT
                                      : tf == X::TF_16_16_16_16_FLOAT || tf == X::TF_16_16_16_16_EXPAND ? VK_FORMAT_R16G16B16A16_SFLOAT
                                      : tf == X::TF_32_32_FLOAT        ? VK_FORMAT_R32G32_SFLOAT
                                      : tf == X::TF_32_32_32_32_FLOAT  ? VK_FORMAT_R32G32B32A32_SFLOAT
                                      : X::texture_float_texels(tf)    ? VK_FORMAT_R32_SFLOAT
                                                                       : TARGET_FORMAT;
                const size_t texel_bytes = X::texture_as16(tf) || words16 ? 8 : X::texture_half_single(tf) ? 4 : float_vector ? size_t{1} << texel_log2 : normalised16 ? size_t{2} << texel_log2 : packed10 ? 16 : 4;
                if (kind < 0) {
                    report_unmodelled("xenos renderer", "a texture read from a resolve's GPU copy in a format not decoded there: black", tf);
                    continue;
                }
                const u64 layout_words[3] = {u64{f[1] & 0xff} | u64{pitch} << 8 | u64{tiled} << 40 | u64{faces} << 41,
                                             u64{width} << 32 | height, stride | X::texture_decode_bits(f) << 32};
                // Keyed by the newest write over its own bytes (range_version), not its copy's.
                const u32 texture_end = static_cast<u32>(std::min<u64>(
                    u64{address} + (faces > 1 ? u64{stride} * faces : X::surface_bytes(tf, pitch, height, tiled)), 0xffffffffu));
                // The whole texture in that copy: a texture whose bytes run past the copy holding its first one would read
                // past its end (another copy's bytes, or none).
                if (!gathered && u64{overlay ? c.texture_overlay_end[slot] : texture_end} > u64{home_base} + home->size) {
                    static u32 said = 0;
                    if (said < 40) {
                        ++said;
                        u32 others = 0;
                        for (const auto &[b, m] : walked)
                            if (u64{b} < texture_end && u64{b} + m.size > u64{home_base} + home->size) ++others;
                        std::fprintf(stderr, "[xenos renderer] a texture at %08x-%08x (format %u %ux%u) decoded from a GPU copy at %08x-%08llx that "
                                             "ends before it; %u other copies hold its rest\n",
                                     address, texture_end, tf, width, height, home_base, static_cast<unsigned long long>(u64{home_base} + home->size), others);
                    }
                    report_unmodelled("xenos renderer", "a texture read from a resolve's GPU copy that ends before the texture does", address);
                }
                // XBOX360_RANGE_KEYS=0: by the copy's write serial, as before.
                static const bool range_keys = [] {
                    const char *v = test_env("XBOX360_RANGE_KEYS");
                    return !v || v[0] != '0';
                }();
                const auto key = std::make_tuple(home_base, range_keys ? range_version(address, texture_end) : home->written, address,
                                                 XXH3_64bits(layout_words, sizeof layout_words) ^ (f[0] & ~0x7fc00u)); // (its wrap modes, bits 10-18, are the sampler's)
                if (const auto hit = decoded.find(key); !overlay && hit != decoded.end()) {
                    bound.images[used] = {sampler(f, !filterable(hit->second.second)), hit->second.first, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    bound.binding[slot] = in_order(slot, used++);
                    continue;
                }
                // Decoded by an earlier batch from the copy as it still is (its write serial the same): that image.
                if (const auto kept = decode_cache.find(key); !overlay && kept != decode_cache.end()) {
                    kept->second.used = batch_number, kept->second.read = true, kept->second.begun = 0;
                    ++decode_cache_hits;
                    decoded[key] = {kept->second.img.view, kept->second.host};
                    bound.images[used] = {sampler(f, !filterable(kept->second.host)), kept->second.img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    bound.binding[slot] = in_order(slot, used++);
                    continue;
                }
                pending_decode d;
                u32 image_format = 0;
                const auto push_of = [&]() -> untile_push {
                    return {address - home_base, width, height, pitch, faces, stride, tiled ? (volume3d ? 2u : 1u) : 0u, (f[1] >> 6) & 3,
                            static_cast<u32>(kind == 8 && host != VK_FORMAT_R16G16B16A16_UNORM ? 9 : kind), texel_log2, (f[0] & ~3u) | (f[3] & 1), home->size,
                            decode_scale(f), image_format, 0, 0};
                };
                // Decoded before, and written over since: the parts written decoded again into that image (the draws reading
                // it as it was come before the resolves that wrote them), or all of it. Red Dead Redemption resolves its
                // surfaces in two strips and reads each surface after either: every read had decoded all of it anew.
                if (partial_decodes && range_keys && !overlay && tiled && faces == 1 && !volume && texture_end <= u64{home_base} + home->size) {
                    auto last = decode_cache.end();
                    for (auto it = decode_cache.begin(); it != decode_cache.end(); ++it)
                        if (std::get<2>(it->first) == address && std::get<3>(it->first) == std::get<3>(key) &&
                            (last == decode_cache.end() || std::get<1>(it->first) > std::get<1>(last->first)))
                            last = it;
                    if (last != decode_cache.end() && (last->second.img.usage & VK_IMAGE_USAGE_STORAGE_BIT) && last->second.host == host && storable(host, image_format)) {
                        if (!parts_written(std::get<1>(last->first), address, texture_end, pitch, texel_log2, width, height, d.parts))
                            d.parts.assign(1, VkRect2D{{0, 0}, {width, rows}});
                        else ++decode_cache_parts;
                        auto node = decode_cache.extract(last);
                        node.key() = key;
                        cached_decode &kept = decode_cache.insert(std::move(node)).position->second;
                        kept.used = batch_number, kept.looked = range_writes_ever, kept.stale = false, kept.read = true;
                        d.img = kept.img;
                        d.direct = d.again = true;
                        d.base = home_base, d.written = home->written, d.rows = rows, d.push = push_of();
                        decoded[key] = {kept.img.view, host};
                        bound.images[used] = {sampler(f, !filterable(host)), kept.img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                        bound.binding[slot] = in_order(slot, used++);
                        if (times.phases && !d.parts.empty()) ++times.decode_shapes[{tf, d.parts[0].extent.width, d.parts[0].extent.height, 1u}];
                        if (!d.parts.empty()) decodes[home->made_at == SIZE_MAX ? 0 : home->made_at + 1].push_back(std::move(d));
                        continue;
                    }
                }
                // (XBOX360_DECODE_DUMP reads the staging buffer.)
                static const bool dumping = test_env("XBOX360_DECODE_DUMP") != nullptr;
                d.direct = direct_decodes && !dumping && storable(host, image_format);
                if (!make_image(width, rows, host, VK_SAMPLE_COUNT_1_BIT,
                                VK_IMAGE_USAGE_SAMPLED_BIT | (d.direct ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_TRANSFER_DST_BIT) |
                                    (decoded_check ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0), d.img) ||
                    (!d.direct && !make_buffer(VkDeviceSize{width} * rows * texel_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, d.texels))) {
                    error = "xenos renderer: a texture's image could not be made";
                    made.images.push_back(d.img);
                    made.buffers.push_back(d.texels);
                    release();
                    vkEndCommandBuffer(cb);
                    return false;
                }
                // Kept across batches where it can be (a whole texture from one copy), else freed with this batch. An
                // overlay the command processor keyed (its bytes, the resolves over it): kept under that key as a
                // texture is (texture_cache), bound by it from then on, freed when the command processor drops it.
                const bool keep_decode = !overlay && decode_cache_budget;
                const bool keyed_overlay = overlay && c.texture_keys[slot];
                if (keyed_overlay) {
                    const size_t bytes = size_t{width} * rows * host_bytes(host);
                    if (const auto old = texture_cache.find(c.texture_keys[slot]); old != texture_cache.end()) {
                        texture_cache_bytes -= old->second.bytes;
                        made.images.push_back(old->second.img);
                    }
                    texture_cache[c.texture_keys[slot]] = {d.img, batch_number, bytes};
                    texture_cache_bytes += bytes;
                } else if (!keep_decode) {
                    made.images.push_back(d.img);
                }
                if (d.texels.handle) made.buffers.push_back(d.texels);
                if (overlay) {
                    const auto &bytes = c.memory[static_cast<size_t>(c.textures[slot])].bytes;
                    const size_t whole = gathered ? c.texture_overlay_end[slot] - address : bytes.size();
                    if (!make_buffer(std::max<VkDeviceSize>((whole + 3) & ~size_t{3}, 4), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, d.seed)) {
                        error = "xenos renderer: a texture's buffer could not be made";
                        release();
                        vkEndCommandBuffer(cb);
                        return false;
                    }
                    made.buffers.push_back(d.seed);
                    if (gathered) {
                        u8 *const to = static_cast<u8 *>(d.seed.mapped);
                        const u8 *rest = bytes.data();
                        u32 at = address;
                        const auto ram_part = [&](u32 end) {
                            std::memcpy(to + (at - address), rest, end - at);
                            rest += end - at;
                        };
                        for (auto p = part_first; p != part_last; ++p) ram_part(p->begin), at = p->end;
                        ram_part(c.texture_overlay_end[slot]);
                    } else
                        std::memcpy(d.seed.mapped, bytes.data(), bytes.size());
                    vmaFlushAllocation(vk->allocator, d.seed.allocation, 0, VK_WHOLE_SIZE);
                    // Every copy over the range (each part of it, where gathered), the newest last; decoded after the last of them made.
                    size_t after = home->made_at == SIZE_MAX ? 0 : home->made_at + 1;
                    const auto lay_range = [&](u32 ob, u32 oe) {
                        for (const auto &[b, m] : walked) {
                            if (b >= oe) break;
                            if (u64{b} + m.size <= ob) continue;
                            const u32 at = std::max(ob, b), end = static_cast<u32>(std::min<u64>(oe, u64{b} + m.size));
                            if (at - address >= whole) continue;
                            const u32 n = std::min<u32>(end - at, static_cast<u32>(whole) - (at - address));
                            if (!n) continue;
                            d.lays.push_back({b, at - b, at - address, n, m.written});
                            if (m.made_at != SIZE_MAX) after = std::max(after, m.made_at + 1);
                        }
                    };
                    if (gathered)
                        for (auto p = part_first; p != part_last; ++p) lay_range(p->begin, p->end);
                    else lay_range(c.texture_overlay_begin[slot], c.texture_overlay_end[slot]);
                    std::sort(d.lays.begin(), d.lays.end(), [](const auto &x, const auto &y) { return x.written < y.written; });
                    d.base = home_base;
                    d.written = home->written;
                    d.rows = rows;
                    d.push = {0u, width, height, pitch, faces, stride, tiled ? (volume3d ? 2u : 1u) : 0u, (f[1] >> 6) & 3, static_cast<u32>(kind == 8 && host != VK_FORMAT_R16G16B16A16_UNORM ? 9 : kind), texel_log2, (f[0] & ~3u) | (f[3] & 1),
                              home->size, decode_scale(f), image_format, 0, 0};
                    bound.images[used] = {sampler(f, !filterable(host)), d.img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    bound.binding[slot] = in_order(slot, used++);
                    decodes[after].push_back(std::move(d));
                    continue;
                }
                d.base = home_base;
                d.written = home->written;
                d.rows = rows;
                d.push = push_of();
                if (overlay) d.push.offset = 0;
                if (!overlay) decoded[key] = {d.img.view, host};
                if (keep_decode) {
                    const u64 bytes = u64{width} * rows * host_bytes(host);
                    cached_decode &kept = decode_cache[key];
                    kept = {d.img, host, bytes, batch_number, address, texture_end, range_writes_ever};
                    kept.form = {width, height, pitch, d.push.endian, d.push.kind, texel_log2, d.push.signs, image_format, d.push.scale, d.direct && tiled && faces == 1 && !volume};
                    kept.read = true;
                    decode_cache_bytes += bytes;
                    ++decode_cache_made;
                }
                if (times.phases) {
                    const u64 kw[4] = {home_base, home->written, address, std::get<3>(key)};
                    times.note_decode(XXH3_64bits(kw, sizeof kw));
                    ++times.decode_shapes[{tf, width, height, tiled ? 1u : 0u}];
                }
                bound.images[used] = {sampler(f, !filterable(host)), d.img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                bound.binding[slot] = in_order(slot, used++);
                decodes[home->made_at == SIZE_MAX ? 0 : home->made_at + 1].push_back(d);
                // XBOX360_DECODE_LOG=address (a debugging aid): each decode of the texture there from a GPU copy, as planned.
                if (static const char *log_at = test_env("XBOX360_DECODE_LOG"); log_at && std::strtoul(log_at, nullptr, 16) == address)
                    std::fprintf(stderr, "[xenos decode log] batch %llu: command %zu reads %08x (format %u %ux%u endian %u) from the copy at %08x+%x "
                                         "written %llu, decoded before command %zu\n",
                                 static_cast<unsigned long long>(batch_number), n, address, tf, width, height, (f[1] >> 6) & 3, home_base, home->size,
                                 static_cast<unsigned long long>(home->written), home->made_at == SIZE_MAX ? size_t{0} : home->made_at + 1);
                continue;
            }
            if (c.texture_links[slot] && used < TEXTURE_BINDINGS) {
                // A resolve's surface not in RAM yet: the picture the renderer kept of it.
                const auto found = pictures.find(c.texture_links[slot] - 1);
                if (found == pictures.end()) {
                    report_unmodelled("xenos renderer", "a texture linked to a resolve with no picture kept: black");
                    continue;
                }
                picture &pic = found->second;
                const bool float_picture = pic.img.format == VK_FORMAT_R32_SFLOAT;
                ++links_bound;
                if (pic.storage) ++links_bound_depth;
                else if (float_picture) ++links_bound_float;
                if ((c.fetch[6 * slot + 1] & 0x3f) == X::TF_8_8_8_8_AS_16_16_16_16) ++links_bound_as16;
                // The texels it reads: the picture whole, or cut from its origin where the texture is smaller (copied after
                // the batch's last resolve into it before this draw); its components reversed where it reads the bytes in
                // the other order of 32.
                const u32 lv = c.texture_link_view[slot], lw = lv & 0x3fff, lh = (lv >> 14) & 0x3fff;
                const bool reverse = (lv >> 31) != 0;
                VkImageView view = pic.swap ? pic.swapped : pic.img.view;
                if (lw && lh && (lw != pic.img.width || lh != pic.img.height)) {
                    const u32 dest = c.texture_links[slot] - 1;
                    const auto at = picture_at.find(dest);
                    const size_t after = at == picture_at.end() ? 0 : at->second + 1;
                    const auto key = std::make_tuple(dest, lv, after);
                    if (const auto hit = crops.find(key); hit != crops.end()) {
                        view = hit->second;
                    } else {
                        pending_decode d;
                        if (lw > pic.img.width || lh > pic.img.height ||
                            !make_image(lw, lh, pic.img.format, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, d.img)) {
                            made.images.push_back(d.img);
                            report_unmodelled("xenos renderer", "a linked texture larger than its picture, or its cut not made: black");
                            continue;
                        }
                        made.images.push_back(d.img);
                        view = d.img.view;
                        if (pic.swap || reverse) {
                            view = picture_view(d.img.handle, d.img.format, pic.swap, reverse);
                            if (!view) {
                                report_unmodelled("xenos renderer", "a linked texture's view not made: black");
                                continue;
                            }
                            made.views.push_back(view);
                        }
                        d.crop_from = pic.img.handle;
                        d.crop_w = lw, d.crop_h = lh;
                        decodes[after].push_back(std::move(d));
                        crops[key] = view;
                        ++links_cropped;
                        if (reverse) ++links_reversed;
                    }
                } else if (reverse) {
                    VkImageView &r = pic.reversed[pic.swap ? 1 : 0];
                    if (!r) r = picture_view(pic.img.handle, pic.img.format, pic.swap, true);
                    if (!r) {
                        report_unmodelled("xenos renderer", "a linked texture's view not made: black");
                        continue;
                    }
                    view = r;
                    ++links_reversed;
                }
                bound.images[used] = {sampler(&c.fetch[6 * slot], float_picture && !float_filterable()), view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                bound.binding[slot] = in_order(slot, used++);
                continue;
            }
            if (c.textures[slot] < 0 && c.texture_keys[slot] && used < TEXTURE_BINDINGS) {
                // Not copied: the command processor counts it as held here (texture_index).
                const u32 *f = &c.fetch[6 * slot];
                const auto hit = texture_cache.find(c.texture_keys[slot]);
                if (hit == texture_cache.end()) {
                    report_unmodelled("xenos renderer", "a texture the command processor counts as cached is not: black");
                    continue;
                }
                hit->second.used = batch_number;
                bound.images[used] = {sampler(f, !filterable(hit->second.img.format)), hit->second.img.view,
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                bound.binding[slot] = in_order(slot, used++);
                continue;
            }
            if (c.textures[slot] < 0) continue;
            if (used == TEXTURE_BINDINGS) {
                error = "xenos renderer: a draw reads more than 32 textures";
                release();
                vkEndCommandBuffer(cb);
                return false;
            }
            const u32 *f = &c.fetch[6 * slot];
            const auto &bytes = c.memory[static_cast<size_t>(c.textures[slot])].bytes;
            // A 3D texture's size: 11, 11 and 10 bits (width, height, depth); 2D and cube: 13 and 13.
            const bool volume = ((f[5] >> 9) & 3) == 2;
            const u32 pitch = ((f[0] >> 22) & 0x1ff) * 32;
            const u32 width = volume ? (f[2] & 0x7ff) + 1 : (f[2] & 0x1fff) + 1;
            const u32 height = volume ? ((f[2] >> 11) & 0x7ff) + 1 : ((f[2] >> 13) & 0x1fff) + 1;
            const u32 endian = (f[1] >> 6) & 3;
            const bool tiled = f[0] >> 31;
            // A cube map: its six faces stacked in one image, face n in rows n h to (n + 1) h - 1
            // (xenos_ops.glsl's xenos_texture_cube), each decoded from its own stride in memory; a 3D
            // texture's slices the same way (xenos_texture_3d; each read as a 2D surface: xenos_draw).
            const bool cube = ((f[5] >> 9) & 3) == 3;
            // A stacked texture's layers (dword 1 bit 10, 6 bits of depth) the same way.
            const bool stacked = ((f[5] >> 9) & 3) == 1 && ((f[1] >> 10) & 1);
            const u32 faces = cube ? 6 : volume ? ((f[2] >> 22) & 0x3ff) + 1 : stacked ? ((f[2] >> 26) & 0x3f) + 1 : 1, rows = height * faces;
            const u32 stride = faces <= 1 ? 0 : volume ? X::volume_stride(f[1] & 0x3f, pitch, height, tiled)
                                                       : X::slice_stride(f[1] & 0x3f, pitch, height, tiled);
            // 32-bit float (k_32_FLOAT): its words as they are, one red float a texel; 16:16 and
            // 16:16:16:16 float, 32:32 and 32:32:32:32 float the same in the host's format of that
            // layout; the rest as RGBA8.
            const u32 tf = f[1] & 0x3f, texel_log2 = X::texel_bytes_log2(tf);
            const bool float_vector = X::texture_float_vector(tf), normalised16 = X::texture_normalised16(tf),
                       ten = X::texture_ten_words(f), packed10 = X::texture_packed_word(tf) && !ten;
            const VkFormat words16 = sixteen_words(f);
            const VkFormat unpacked = ten ? PACKED10_FORMAT : words16 ? words16 : tf == X::TF_8 ? VK_FORMAT_R8_UNORM : tf == X::TF_8_8 ? VK_FORMAT_R8G8_UNORM
                                  : X::texture_as16(tf) ? as16_format() : tf == X::TF_16 ? VK_FORMAT_R32_SFLOAT : tf == X::TF_16_16 ? VK_FORMAT_R32G32_SFLOAT
                                  : tf == X::TF_16_16_16_16 || packed10 ? VK_FORMAT_R32G32B32A32_SFLOAT
                                  : X::texture_half_single(tf)     ? VK_FORMAT_R32_SFLOAT
                                  : tf == X::TF_16_16_FLOAT || tf == X::TF_16_16_EXPAND ? VK_FORMAT_R16G16_SFLOAT
                                  : tf == X::TF_16_16_16_16_FLOAT || tf == X::TF_16_16_16_16_EXPAND ? VK_FORMAT_R16G16B16A16_SFLOAT
                                  : tf == X::TF_32_32_FLOAT        ? VK_FORMAT_R32G32_SFLOAT
                                  : tf == X::TF_32_32_32_32_FLOAT  ? VK_FORMAT_R32G32B32A32_SFLOAT
                                  : X::texture_float_texels(tf)    ? VK_FORMAT_R32_SFLOAT
                                                                   : TARGET_FORMAT;
            const size_t texel_bytes = X::texture_sixteen_words(f) && !words16 ? X::host_texel_bytes(tf) : X::host_texel_bytes(f);
            // Decoded before where the same bytes had the same layout: the cached image.
            const u64 layout_words[3] = {u64{f[1] & 0xff} | u64{pitch} << 8 | u64{tiled} << 40 | u64{faces} << 41,
                                         u64{width} << 32 | height, stride | X::texture_decode_bits(f) << 32};
            const u64 key = c.texture_keys[slot] ? c.texture_keys[slot]
                                                 : XXH3_64bits_withSeed(bytes.data(), bytes.size(), XXH3_64bits(layout_words, sizeof layout_words));
            if (const auto hit = texture_cache.find(key); hit != texture_cache.end()) {
                hit->second.used = batch_number;
                bound.images[used] = {sampler(f, !filterable(hit->second.img.format)), hit->second.img.view,
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                bound.binding[slot] = in_order(slot, used++);
                continue;
            }
            // Its mip levels the CP copied (a 2D texture's stored on their own: xenos_texture.h
            // mip_levels), each in the staging buffer after the base.
            X::mip_level mips[X::MAX_MIP_LEVELS];
            u32 mip_count = 0;
            const std::vector<u8> *mip_bytes = nullptr;
            std::array<size_t, X::MAX_MIP_LEVELS> mip_staging{};
            // A cube's or stacked texture's levels: each its faces or layers stacked as the base's are,
            // so only those levels whose faces are whole rows of the image's own level (its height
            // halved that many times without a remainder).
            if (c.texture_mips[slot] >= 0 && !volume) {
                mip_bytes = &c.memory[static_cast<size_t>(c.texture_mips[slot])].bytes;
                mip_count = X::mip_levels(f[1] & 0x3f, width, height, tiled, (f[5] >> 11) & 1, (f[4] >> 6) & 0xf, mips, faces);
                if (faces > 1) mip_count = std::min<u32>(mip_count, static_cast<u32>(std::countr_zero(height)));
            }
            // As the host's blocks, where every face stacked on the first starts at a block's row, in every level.
            const u32 bc = block_textures ? X::texture_bc(tf) : 0;
            bool as_blocks = bc != 0;
            if (faces > 1) {
                as_blocks &= height % 4 == 0;
                for (u32 level = 0; level < mip_count; ++level) as_blocks &= mips[level].height % 4 == 0;
            }
            const VkFormat host = as_blocks ? BLOCK_FORMATS[bc] : unpacked;
            const auto surface_bytes = [as_blocks, texel_bytes, log2 = as_blocks ? X::block_bytes_log2(tf) : 0](u32 w, u32 h) {
                return as_blocks ? (size_t{(w + 3) / 4} * ((h + 3) / 4)) << log2 : size_t{w} * h * texel_bytes;
            };
            size_t staging_bytes = surface_bytes(width, height) * faces;
            for (u32 level = 0; level < mip_count; ++level) {
                mip_staging[level] = staging_bytes;
                staging_bytes += surface_bytes(mips[level].width, mips[level].height) * faces;
            }
            image img;
            buffer staging;
            if (!make_image(width, rows, host, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, img,
                            1 + mip_count) ||
                !make_buffer(staging_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, staging)) {
                error = "xenos renderer: a texture's image could not be made";
                made.images.push_back(img);
                made.buffers.push_back(staging);
                release();
                vkEndCommandBuffer(cb);
                return false;
            }
            texture_cache[key] = {img, batch_number, staging_bytes};
            texture_cache_bytes += staging_bytes;
            fresh_textures.push_back(key);
            made.buffers.push_back(staging);
            // 8:8:8:8, x in the low byte of the word the GPU reads (after the constant's swap): the
            // image's R8G8B8A8 bytes in memory order. 8 (format 2): one byte, read from its 32-bit
            // word after the swap, as red (Xenia's R8 for k_8: 0 green and blue, 1 alpha). 8:8 (format
            // 10): its 16 bits from their word after the swap, x red and y green (Xenia's R8G8).
            const bool eight = (f[1] & 0x3f) == X::TF_8, eight_eight = (f[1] & 0x3f) == X::TF_8_8;
            const u32 packed16 = X::texture_packed16(f[1] & 0x3f) ? f[1] & 0x3f : 0;
            // 24:8 and 24:8 float: a depth target's words, their depth (bits 8-31) made a float.
            const u32 depth_texels = X::texture_depth(f[1] & 0x3f) ? f[1] & 0x3f : 0;
            // One 2D surface (a face, a slice or a mip level) decoded into `dst`: its bytes, its row pitch
            // and size in texels.
            // (By value, this and decode_at: a helper runs them, the render thread gone on.)
            const auto decode_surface = [=](const u8 *data, size_t size, u32 pitch, u32 width, u32 height, u8 *dst) {
            auto *out = reinterpret_cast<u32 *>(dst);
            if (X::texture_as16(tf)) {
                // "As 16:16:16:16": 16 bits a component (RGBA16, red in the low half), filtered at that:
                // 8:8:8:8's bytes widened exactly (times 257), DXT's palettes computed at 16 bits; as
                // halves where the device cannot filter 16-bit unsigned normalised.
                auto *texels = reinterpret_cast<u64 *>(dst);
                if (tf == X::TF_8_8_8_8_AS_16_16_16_16) {
                    for (u32 y = 0; y < height; ++y)
                        for (u32 x = 0; x < width; ++x) {
                            const size_t at = 4 * (tiled ? X::tiled_offset_2d(x, y, pitch, 2) : size_t{y} * pitch + x);
                            u32 word = 0;
                            if (at + 4 <= size) std::memcpy(&word, data + at, 4);
                            word = gpu_swap(word, endian);
                            u64 v = 0;
                            for (u32 k = 0; k < 4; ++k) v |= u64{((word >> (8 * k)) & 0xff) * 257} << (16 * k);
                            texels[size_t{y} * width + x] = v;
                        }
                } else {
                    X::decode_compressed16(tf, data, size, pitch, width, height, endian, tiled, texels);
                }
                if (host != VK_FORMAT_R16G16B16A16_UNORM)
                    for (size_t i = 0; i < size_t{width} * height; ++i) {
                        u64 h = 0;
                        for (u32 k = 0; k < 4; ++k)
                            h |= u64{float_to_half(static_cast<float>((texels[i] >> (16 * k)) & 0xffff) / 65535.0f)} << (16 * k);
                        texels[i] = h;
                    }
            } else if (X::texture_compressed(f[1] & 0x3f)) {
                // DXT: its blocks decoded to RGBA8 here (xenos_texture.h).
                X::decode_compressed(f[1] & 0x3f, data, size, pitch, width, height, endian, tiled, out);
            } else if (tf == X::TF_16) {
                // One 16-bit component (its two bytes within the swapped word, as 16-bit float's) by its
                // sign, times 2^(the exponent adjust), as one 32-bit float.
                const float scale = decode_scale(f);
                const u32 s = (f[0] >> 2) & 3;
                const bool integer = f[3] & 1;
                auto *texels = reinterpret_cast<float *>(dst);
                for (u32 y = 0; y < height; ++y)
                    for (u32 x = 0; x < width; ++x) {
                        const size_t at = 2 * (tiled ? X::tiled_offset_2d(x, y, pitch, 1) : size_t{y} * pitch + x);
                        u32 word = 0;
                        if ((at & ~size_t{3}) + 4 <= size) std::memcpy(&word, data + (at & ~size_t{3}), 4);
                        const u32 v = (gpu_swap(word, endian) >> (8 * (at & 2))) & 0xffff;
                        const float n = integer ? (s == 1 ? static_cast<float>(static_cast<i16>(v)) : static_cast<float>(v))
                                        : s == 1 ? std::max(-1.0f, static_cast<float>(static_cast<i16>(v)) / 32767.0f)
                                        : s == 2 ? static_cast<float>(v) / 65535.0f * 2.0f - 1.0f
                                                 : static_cast<float>(v) / 65535.0f;
                        texels[size_t{y} * width + x] = n * scale;
                    }
            } else if (normalised16 && !words16) {
                // Each 16-bit component (x the low half of the first word after the swap) by its sign
                // (unsigned, signed, biased; gamma read as unsigned), times 2^(the exponent adjust).
                const u32 words = 1u << (texel_log2 - 2), count = 2 * words;
                const float scale = decode_scale(f);
                u32 sign[4];
                for (u32 k = 0; k < 4; ++k) sign[k] = (f[0] >> (2 + 2 * k)) & 3;
                const bool integer = f[3] & 1;
                auto *texels = reinterpret_cast<float *>(dst);
                for (u32 y = 0; y < height; ++y)
                    for (u32 x = 0; x < width; ++x) {
                        const size_t at = (size_t{4} << (texel_log2 - 2)) * (tiled ? X::tiled_offset_2d(x, y, pitch, texel_log2) : size_t{y} * pitch + x);
                        float *texel = texels + (size_t{y} * width + x) * count;
                        for (u32 k = 0; k < words; ++k) {
                            u32 word = 0;
                            if (at + 4 * k + 4 <= size) std::memcpy(&word, data + at + 4 * k, 4);
                            word = gpu_swap(word, endian);
                            for (u32 h = 0; h < 2; ++h) {
                                const u32 v = (word >> (16 * h)) & 0xffff, s = sign[2 * k + h];
                                const float n = integer ? (s == 1 ? static_cast<float>(static_cast<i16>(v)) : static_cast<float>(v))
                                                : s == 1 ? std::max(-1.0f, static_cast<float>(static_cast<i16>(v)) / 32767.0f)
                                                : s == 2 ? static_cast<float>(v) / 65535.0f * 2.0f - 1.0f
                                                         : static_cast<float>(v) / 65535.0f;
                                texel[2 * k + h] = n * scale;
                            }
                        }
                    }
            } else if (packed10) {
                // 2:10:10:10 (x in bits 0-9, y 10-19, z 20-29, w 30-31 of the word after the swap), 10:11:11
                // or 11:11:10 (w 1): each by its sign as the 16-bit formats', times 2^(the exponent adjust).
                const float scale = decode_scale(f);
                const bool integer = f[3] & 1;
                auto *texels = reinterpret_cast<float *>(dst);
                for (u32 y = 0; y < height; ++y)
                    for (u32 x = 0; x < width; ++x) {
                        const size_t at = 4 * (tiled ? X::tiled_offset_2d(x, y, pitch, 2) : size_t{y} * pitch + x);
                        u32 word = 0;
                        if (at + 4 <= size) std::memcpy(&word, data + at, 4);
                        word = gpu_swap(word, endian);
                        float *texel = texels + (size_t{y} * width + x) * 4;
                        for (u32 k = 0, shift = 0; k < 4; ++k) {
                            const u32 bits = X::packed_word_bits(tf, k);
                            if (!bits) {
                                texel[k] = 1.0f;
                                continue;
                            }
                            const u32 max = (1u << bits) - 1, v = (word >> shift) & max, s = (f[0] >> (2 + 2 * k)) & 3;
                            shift += bits;
                            const i32 as_signed = static_cast<i32>(v << (32 - bits)) >> (32 - bits);
                            const float n = integer ? (s == 1 ? static_cast<float>(as_signed) : static_cast<float>(v))
                                            : s == 1 ? std::max(-1.0f, static_cast<float>(as_signed) / static_cast<float>(max >> 1))
                                            : s == 2 ? static_cast<float>(v) / static_cast<float>(max) * 2.0f - 1.0f
                                                     : static_cast<float>(v) / static_cast<float>(max);
                            texel[k] = n * scale;
                        }
                    }
            } else if (X::texture_half_single(tf)) {
                // 16-bit float: the half at the texel's byte offset within its swapped 32-bit word,
                // widened to one 32-bit float (the host's R32).
                auto *texels = reinterpret_cast<float *>(dst);
                for (u32 y = 0; y < height; ++y)
                    for (u32 x = 0; x < width; ++x) {
                        const size_t at = 2 * (tiled ? X::tiled_offset_2d(x, y, pitch, 1) : size_t{y} * pitch + x);
                        u32 word = 0;
                        if ((at & ~size_t{3}) + 4 <= size) std::memcpy(&word, data + (at & ~size_t{3}), 4);
                        texels[size_t{y} * width + x] = half_to_float(static_cast<u16>(gpu_swap(word, endian) >> (8 * (at & 2))));
                    }
            } else if (float_vector || words16) {
                // 8 or 16 bytes a texel: each 32-bit word after the swap, in memory order.
                const u32 words = static_cast<u32>(texel_bytes / 4);
                auto *texels = reinterpret_cast<u32 *>(dst);
                for (u32 y = 0; y < height; ++y)
                    for (u32 x = 0; x < width; ++x) {
                        const size_t at = texel_bytes * (tiled ? X::tiled_offset_2d(x, y, pitch, texel_log2) : size_t{y} * pitch + x);
                        for (u32 k = 0; k < words; ++k) {
                            u32 word = 0;
                            if (at + 4 * k + 4 <= size) std::memcpy(&word, data + at + 4 * k, 4);
                            texels[(size_t{y} * width + x) * words + k] = gpu_swap(word, endian);
                        }
                    }
            } else if (packed16) {
                X::decode_packed16(packed16, data, size, pitch, width, height, endian, tiled, out);
            } else {
                // By 32x32 macro tiles: a texel's place is its tile's (the tile origin's) plus
                // one that depends on its place in the tile alone (tested against
                // tiled_offset_2d over every texel of many pitches and sizes), from a table.
                // Each texel's own address arithmetic had been ~11% of this thread at
                // BioShock Infinite's title screen (its video's planes, 8-bit, each frame).
                static const auto in_tile = [] {
                    std::array<std::array<u32, 1024>, 3> t{};
                    for (u32 b = 0; b < 3; ++b)
                        for (u32 y = 0; y < 32; ++y)
                            for (u32 x = 0; x < 32; ++x) t[b][y * 32 + x] = X::tiled_offset_2d(x, y, 32, b);
                    return t;
                }();
                // Each texel's place (in texels from the base) to `put`, with its number in the surface.
                const auto each_texel = [&](u32 log2b, auto &&put) {
                    if (!tiled) {
                        for (u32 y = 0; y < height; ++y)
                            for (u32 x = 0; x < width; ++x) put(size_t{y} * width + x, y * pitch + x);
                        return;
                    }
                    const u32 *table = in_tile[log2b].data();
                    for (u32 ty = 0; ty < height; ty += 32)
                        for (u32 tx = 0; tx < width; tx += 32) {
                            const u32 base = X::tiled_offset_2d(tx, ty, pitch, log2b);
                            const u32 y_end = std::min(height, ty + 32), x_end = std::min(width, tx + 32);
                            for (u32 y = ty; y < y_end; ++y) {
                                const u32 *row = table + (y & 31) * 32;
                                for (u32 x = tx; x < x_end; ++x) put(size_t{y} * width + x, base + row[x & 31]);
                            }
                        }
                };
                if (eight || eight_eight) {
                    // Their bytes alone, each from its place in the word before the swap.
                    const u32 swap = endian == 1 ? 1 : endian == 2 ? 3 : endian == 3 ? 2 : 0;
                    const auto byte = [&](u32 at) -> u8 { return (at | 3u) < size ? data[at ^ swap] : 0; };
                    if (eight) return each_texel(0, [&](size_t to, u32 at) { dst[to] = byte(at); });
                    return each_texel(1, [&](size_t to, u32 at) { dst[2 * to] = byte(2 * at), dst[2 * to + 1] = byte(2 * at + 1); });
                }
                // A texel from its place (in texels from the base): a 32-bit word.
                const auto texel = [&](u32 at) -> u32 {
                    at *= 4;
                    u32 word = 0;
                    if (at + 4 <= size) std::memcpy(&word, data + at, 4);
                    word = gpu_swap(word, endian);
                    if (depth_texels) {
                        const u32 d = word >> 8;
                        word = std::bit_cast<u32>(depth_texels == X::TF_24_8_FLOAT ? from_20e4(d) : static_cast<float>(d) / 16777215.0f);
                    }
                    return word;
                };
                each_texel(2, [&](size_t to, u32 at) { out[to] = texel(at); });
            }
            };
            // A surface decoded from its place in the stored one (a packed tail's: x, y in texels): the
            // region up to it decoded, then its rectangle kept.
            const auto decode_at = [=](const u8 *data, size_t size, u32 pitch_at, u32 x, u32 y, u32 w, u32 h, u8 *dst) {
                if (as_blocks) return X::untile_blocks(tf, data, size, pitch_at, x, y, w, h, endian, tiled, dst);
                if (!x && !y) return decode_surface(data, size, pitch_at, w, h, dst);
                std::vector<u8> region(size_t{x + w} * (y + h) * texel_bytes);
                decode_surface(data, size, pitch_at, x + w, y + h, region.data());
                for (u32 r = 0; r < h; ++r)
                    std::memcpy(dst + size_t{r} * w * texel_bytes, region.data() + (size_t{y + r} * (x + w) + x) * texel_bytes, size_t{w} * texel_bytes);
            };
            // A small texture with a packed tail: its base at its place there (the capture's).
            u32 base_x = 0, base_y = 0;
            if (!volume && ((f[5] >> 11) & 1)) X::packed_place(width, height, 0, X::texture_compressed(f[1] & 0x3f) ? 4 : 1, base_x, base_y);
            // A tiled 3D texture of 32-bit texels in 32x32 slices: its texels moved from the 3D layout
            // (xenos_tiling.h tiled_offset_3d_32) to each slice's place as a 2D tiled surface, which the
            // decode reads. Far Cry 3's colour-grading LUT.
            std::vector<u8> retiled;
            const std::vector<u8> *source = &bytes;
            size_t face_stride_used = stride;
            if (volume && tiled && texel_log2 == 2 && !X::texture_compressed(tf) && pitch == 32 && width <= 32 && height <= 32) {
                retiled.assign(size_t{faces} * 4096, 0);
                for (u32 z = 0; z < faces; ++z)
                    for (u32 y = 0; y < 32; ++y)
                        for (u32 x = 0; x < 32; ++x) {
                            const size_t from = size_t{X::tiled_offset_3d_32(x, y, z)} * 4, to = size_t{z} * 4096 + size_t{X::tiled_offset_2d(x, y, 32, 2)} * 4;
                            if (from + 4 <= bytes.size()) std::memcpy(retiled.data() + to, bytes.data() + from, 4);
                        }
                source = &retiled;
                face_stride_used = 4096;
            }
            // Its mip levels (stored on their own: xenos_texture.h mip_levels) come each after the last in the staging buffer, from
            // the mip bytes the CP copied.
            const auto fill = [=, own = source == &retiled, retiled = std::move(retiled), from_ram = &bytes, to = static_cast<u8 *>(staging.mapped),
                               allocator = vk->allocator, filled = staging.allocation] {
                const std::vector<u8> &base = own ? retiled : *from_ram;
                for (u32 face = 0; face < faces; ++face) {
                    const size_t from = size_t{face} * face_stride_used;
                    decode_at(base.data() + std::min(from, base.size()), base.size() > from ? base.size() - from : 0, pitch, base_x, base_y, width, height,
                              to + face * surface_bytes(width, height));
                }
                for (u32 level = 0; level < mip_count; ++level) {
                    const X::mip_level &m = mips[level];
                    const size_t avail = mip_bytes ? mip_bytes->size() : 0;
                    for (u32 face = 0; face < faces; ++face) {
                        const size_t from = m.offset + size_t{face} * m.bytes;
                        decode_at(mip_bytes->data() + std::min(from, avail), avail > from ? avail - from : 0, m.pitch, m.x, m.y, m.width, m.height,
                                  to + mip_staging[level] + face * surface_bytes(m.width, m.height));
                    }
                }
                vmaFlushAllocation(allocator, filled, 0, VK_WHOLE_SIZE);
            };
            // (The debugging aids below read the texels: made at once for them.)
            static const bool looked_at = test_env("XBOX360_TEXTURE_DUMP") || test_env("XBOX360_MIP_CHECK");
            if (looked_at) fill();
            else helpers->put(fill);
            // XBOX360_TEXTURE_DUMP=address[,address...] (a debugging aid): that texture's decoded base
            // (its faces or slices stacked), its host texels as they are, written to
            // texture_<address>_<width>x<rows>_<bytes a texel>.raw in the current folder; `cubes`
            // among them: every cube map, each time it is decoded.
            if (static const char *dump = test_env("XBOX360_TEXTURE_DUMP"); dump) {
                char name[96];
                std::snprintf(name, sizeof name, "%08x", f[1] & ~0xfffu);
                if (std::strstr(dump, name) || (cube && std::strstr(dump, "cubes"))) {
                    std::snprintf(name, sizeof name, "texture_%08x_%ux%u_%zu.raw", f[1] & ~0xfffu, width, rows, texel_bytes);
                    if (FILE *file = std::fopen(name, "wb")) {
                        std::fwrite(staging.mapped, 1, size_t{width} * rows * texel_bytes, file);
                        std::fclose(file);
                        std::fprintf(stderr, "[xenos renderer] XBOX360_TEXTURE_DUMP: %s\n", name);
                    }
                }
            }
            // XBOX360_MIP_CHECK=1: a small texture whose base sits in its packed tail, its level 1 there (the
            // same surface) against a 2x2 box of the base at its place (the first 30).
            if (static const bool mip_check = test_env("XBOX360_MIP_CHECK") != nullptr;
                mip_check && (base_x || base_y) && ((f[4] >> 6) & 0xf) >= 1 && host == VK_FORMAT_R8G8B8A8_UNORM && faces == 1) {
                static u32 checked = 0;
                u32 x1 = 0, y1 = 0;
                const u32 block = X::texture_compressed(f[1] & 0x3f) ? 4 : 1;
                if (checked++ < 30 && X::packed_place(width, height, 1, block, x1, y1)) {
                    const u32 w1 = std::max(width >> 1, 1u), h1 = std::max(height >> 1, 1u);
                    std::vector<u8> one(size_t{w1} * h1 * 4);
                    decode_at(bytes.data(), bytes.size(), pitch, x1, y1, w1, h1, one.data());
                    const u8 *b0 = static_cast<const u8 *>(staging.mapped);
                    double sum = 0;
                    for (u32 y = 0; y < h1; ++y)
                        for (u32 x = 0; x < w1; ++x)
                            for (u32 ch = 0; ch < 4; ++ch) {
                                u32 total = 0;
                                for (u32 dy = 0; dy < 2; ++dy)
                                    for (u32 dx = 0; dx < 2; ++dx)
                                        total += b0[(size_t{std::min(height - 1, y * 2 + dy)} * width + std::min(width - 1, x * 2 + dx)) * 4 + ch];
                                sum += std::abs(total / 4.0 - one[(size_t{y} * w1 + x) * 4 + ch]);
                            }
                    std::fprintf(stderr, "[xenos renderer] XBOX360_MIP_CHECK small %08x format %u %ux%u base at (%u,%u), level 1 at (%u,%u): %.1f\n",
                                 f[1] & ~0xfffu, f[1] & 0x3f, width, height, base_x, base_y, x1, y1, sum / (double(w1) * h1 * 4));
                }
            }
            // XBOX360_MIP_CHECK=1 (a debugging aid): each R8G8B8A8 texture's levels against a 2x2 box of the
            // level before, as a mean difference a channel (0-255), the first 60 textures with levels:
            // a level read from the wrong place (another level, or none) differs far more than a
            // filtered one.
            if (static const bool mip_check = test_env("XBOX360_MIP_CHECK") != nullptr; mip_check && mip_count && host == VK_FORMAT_R8G8B8A8_UNORM) {
                static u32 checked = 0, layered = 0;
                if (const u32 k = faces > 1 ? 0 : checked++; faces > 1 ? layered++ < 30 : k < 40 || (k >= 1000 && k < 1030) || (k >= 3000 && k < 3030)) {
                    std::string line;
                    u32 pw = width, ph = height;
                    const u8 *prev = static_cast<const u8 *>(staging.mapped);
                    for (u32 level = 0; level < mip_count; ++level) {
                        const X::mip_level &m = mips[level];
                        const u8 *cur = static_cast<const u8 *>(staging.mapped) + mip_staging[level];
                        double sum = 0;
                        for (u32 y = 0; y < m.height; ++y)
                            for (u32 x = 0; x < m.width; ++x)
                                for (u32 ch = 0; ch < 4; ++ch) {
                                    u32 total = 0, n = 0;
                                    for (u32 dy = 0; dy < 2; ++dy)
                                        for (u32 dx = 0; dx < 2; ++dx) {
                                            const u32 sx = std::min(pw - 1, x * 2 + dx), sy = std::min(ph - 1, y * 2 + dy);
                                            total += prev[(size_t{sy} * pw + sx) * 4 + ch], ++n;
                                        }
                                    sum += std::abs(double(total) / n - cur[(size_t{y} * m.width + x) * 4 + ch]);
                                }
                        char part[96];
                        const double mean = sum / (double(m.width) * m.height * 4);
                        std::snprintf(part, sizeof part, " %u:%ux%u%s %.1f", level + 1, m.width, m.height, m.x || m.y ? "t" : "", mean);
                        line += part;
                        // A packed level far off: where in its tail surface (up to 128 texels square) the
                        // box of the level before matches best.
                        if (mean > 6 && (m.x || m.y) && mip_bytes) {
                            const u32 tw = std::min(m.pitch, 128u), th = std::min(m.rows, 128u), step = X::texture_compressed(f[1] & 0x3f) ? 4 : 1;
                            std::vector<u8> tail(size_t{tw} * th * 4);
                            const size_t avail = mip_bytes->size();
                            decode_surface(mip_bytes->data() + std::min<size_t>(m.offset, avail), avail > m.offset ? avail - m.offset : 0, m.pitch, tw, th,
                                           tail.data());
                            double best = 1e9;
                            u32 bx = 0, by = 0;
                            for (u32 oy = 0; oy + m.height <= th; oy += step)
                                for (u32 ox = 0; ox + m.width <= tw; ox += step) {
                                    double d = 0;
                                    for (u32 y = 0; y < m.height; ++y)
                                        for (u32 x = 0; x < m.width; ++x)
                                            for (u32 ch = 0; ch < 4; ++ch) {
                                                u32 total = 0;
                                                for (u32 dy = 0; dy < 2; ++dy)
                                                    for (u32 dx = 0; dx < 2; ++dx)
                                                        total += prev[(size_t{std::min(ph - 1, y * 2 + dy)} * pw + std::min(pw - 1, x * 2 + dx)) * 4 + ch];
                                                d += std::abs(total / 4.0 - tail[(size_t{oy + y} * tw + ox + x) * 4 + ch]);
                                            }
                                    d /= double(m.width) * m.height * 4;
                                    if (d < best) best = d, bx = ox, by = oy;
                                }
                            std::snprintf(part, sizeof part, " [at (%u,%u), best (%u,%u) %.1f]", m.x, m.y, bx, by, best);
                            line += part;
                        }
                        prev = cur, pw = m.width, ph = m.height;
                    }
                    std::fprintf(stderr, "[xenos renderer] XBOX360_MIP_CHECK %08x format %u %ux%u%s%s levels %u-%u:%s\n", f[1] & ~0xfffu, f[1] & 0x3f, width,
                                 height, cube ? " cube" : stacked ? " stacked" : "", (f[5] >> 11) & 1 ? " packed" : "", (f[4] >> 2) & 0xf, (f[4] >> 6) & 0xf,
                                 line.c_str());
                }
            }
            if (times.phases) phase(PHASE_UPLOAD); // a texture from RAM uploaded (XBOX360_RENDER_TIMES=5's uploads)
            image_barrier(cb, img.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            std::array<VkBufferImageCopy, 1 + X::MAX_MIP_LEVELS> copies{};
            copies[0].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copies[0].imageExtent = {width, rows, 1};
            for (u32 level = 0; level < mip_count; ++level) {
                VkBufferImageCopy &m = copies[1 + level];
                m.bufferOffset = mip_staging[level];
                m.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level + 1, 0, 1};
                m.imageExtent = {mips[level].width, mips[level].height * faces, 1};
            }
            vkCmdCopyBufferToImage(cb, staging.handle, img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1 + mip_count, copies.data());
            ++recording_makeup[7];
            image_barrier(cb, img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          SAMPLING_STAGES);
            if (times.phases) phase(PHASE_OTHER);
            bound.images[used] = {sampler(f, !filterable(host)), img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            bound.binding[slot] = in_order(slot, used++);
        }
        if (used > texture_bindings) {
            // More than the device binds: each texture (with its sampler) once, whichever slots name it.
            std::array<u32, TEXTURE_BINDINGS> to{};
            u32 kept = 0;
            for (u32 i = 0; i < used; ++i) {
                u32 at = 0;
                while (at < kept && (bound.images[at].sampler != bound.images[i].sampler || bound.images[at].imageView != bound.images[i].imageView)) ++at;
                if (at == kept) bound.images[kept++] = bound.images[i];
                to[i] = at;
            }
            if (kept > texture_bindings) {
                report_unmodelled("xenos renderer", "a draw reads more textures than the device's shaders do: those past its number black");
                kept = texture_bindings;
                bound.images[kept - 1] = {dummy_sampler, dummy_texture.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            }
            for (u32 &at : bound.binding) at = std::min(to[at], kept - 1);
            used = kept;
        }
        if (note.drops) drop(c);
    }
    const auto tr1 = job_times::clock::now();

    struct pending_resolve {
        size_t command{};
        buffer readback;
        bool float32{}; // the target's pixels four 32-bit floats
        bool pair32{};  // two (a 32:32 float target's)
        buffer stencil; // a depth resolve's
        // The destination's bytes over the rectangle's macro tiles as the GPU encoded them (from
        // byte encoded_from of the destination): retire copies the rectangle's own into RAM.
        buffer encoded;
        u32 encoded_from{};
    };
    std::vector<pending_resolve> resolves;
    // The resolves' encoded tiles to read back, copied at the batch's end in one transfer (each had
    // been its own, between the resolve's compute pass and the next render pass; Metal changes
    // encoder for each). A later resolve over the same tiles in the batch may have written them by
    // then: retire stores each rectangle in order, the last one's texels last, as before.
    struct readback_copy {
        VkBuffer from, to;
        VkBufferCopy region;
    };
    std::vector<readback_copy> readback_copies;
    VkFramebuffer current = VK_NULL_HANDLE;
    // The open draw pass's targets, size and colour formats.
    colors current_ts{};
    const target *current_zt = nullptr;
    VkExtent2D current_extent{};
    formats current_formats{};
    if (queries) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 1);
    const auto fail = [&](const char *what) {
        if (error.empty()) error = what;
        if (current) vkCmdEndRenderPass(cb);
        vkEndCommandBuffer(cb);
        drop_batch(); // (its constants may be being written)
        release();
        for (auto &r : resolves) free_buffer(r.readback), free_buffer(r.stencil), free_buffer(r.encoded);
        return false;
    };
    // A memory dependency over every buffer: the earlier stages' writes before the later's accesses.
    const auto memory_barrier = [&](VkPipelineStageFlags from, VkAccessFlags from_access, VkPipelineStageFlags to, VkAccessFlags to_access) {
        widen(from, to, from_access, to_access);
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = from_access;
        mb.dstAccessMask = to_access;
        vkCmdPipelineBarrier(cb, from, to, 0, 1, &mb, 0, nullptr, 0, nullptr);
    };
    // Writes the host reads once the batch is done (exports into RAM, depth resolves' readbacks, occlusion results):
    // made visible to it by one barrier at the batch's end. MoltenVK applies a barrier to the host stage to every
    // resource the device holds; one each had cost the submit thread ~a third of its encoding (Red Dead Redemption).
    // (Where that walk is all the driver does for it, none: host_barriers, in setup.)
    bool host_reads = false;
    // A compute pass's descriptor set: its storage buffers at bindings 0 on.
    // (`last_at`, `last_bytes`: the last one's part bound.)
    const auto compute_set = [&](VkDescriptorSetLayout set_layout_of, std::initializer_list<VkBuffer> buffers, VkDeviceSize last_at = 0,
                                 VkDeviceSize last_bytes = VK_WHOLE_SIZE) -> VkDescriptorSet {
        VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dai.descriptorPool = slot.pool;
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &set_layout_of;
        VkDescriptorSet set{};
        if (vkAllocateDescriptorSets(device, &dai, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
        VkDescriptorBufferInfo infos[4]{};
        VkWriteDescriptorSet writes[4]{};
        u32 i = 0;
        for (VkBuffer b : buffers) {
            infos[i] = {b, 0, VK_WHOLE_SIZE};
            if (i + 1 == buffers.size()) infos[i].offset = last_at, infos[i].range = last_bytes;
            writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &infos[i], nullptr};
            ++i;
        }
        vkUpdateDescriptorSets(device, i, writes, 0, nullptr);
        return set;
    };
    // A set of a layout, its descriptors the caller's to write.
    const auto direct_set = [&](VkDescriptorSetLayout set_layout_of, std::initializer_list<VkWriteDescriptorSet> writes) -> VkDescriptorSet {
        VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dai.descriptorPool = slot.pool;
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &set_layout_of;
        VkDescriptorSet set{};
        if (vkAllocateDescriptorSets(device, &dai, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
        if (writes.size()) vkUpdateDescriptorSets(device, static_cast<u32>(writes.size()), writes.begin(), 0, nullptr);
        return set;
    };
    // The target a resolve's conversion reads itself (direct_resolves), in a layout a compute pass reads.
    struct direct_source {
        VkImageView view{}, stencil{};
        VkImageLayout layout{};
        u32 pipeline{}; // resolve_direct_pipelines': 0 colour, 1 multisampled, 2 depth, 3 multisampled
        u32 source{};   // resolve_push::source
        // The view is the destination's picture (the resolve's pixels there once the caller has copied them, after the
        // encode is recorded or put off): the encode may be put off, reading it when it runs.
        bool put_off{};
        // Nothing is converted: the next command writes all its bytes (overwritten_next).
        bool dead{};
        // The view is a texture's image the resolve writes itself (by_resolve): its texels back into the destination's words by this.
        bool decoded{};
        u32 decoded_kind{}, decoded_flags{};
        float decoded_scale{1.0f};
        VkImageView words{}; // its image as whole numbers: the words as they are (xenos_words.comp), decoded_kind their texel's size
        u32 picture_at{}; // resolve_push::picture_at, where the view is a picture
    };
    // How a texture a resolve has written gives the destination's words back exactly (direct_source's decoded_ fields): its bits, where
    // they are the words (floats); 8:8:8:8 as it is; unsigned 2:10:10:10, 10:11:11, 11:11:10 and 16 bits a component, n / (2^bits - 1)
    // times a power of two in 32-bit floats. False: not known to.
    const auto gives_back = [](const pending_decode &d, direct_source &from) {
        const untile_push &t = d.push;
        const bool plain = !(t.signs & 0x3fdu); // unsigned, normalised
        from.decoded = true, from.view = d.img.view, from.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        if (d.words) {
            from.words = d.words, from.decoded_kind = t.texel_log2;
            return true;
        }
        if (t.kind == 0 && t.image_format == 0) return true;
        if (t.kind == 0 && t.image_format == 7) {
            from.source = 1, from.decoded_kind = 4, from.decoded_flags = 8, from.decoded_scale = 1.0f; // (as a 2:10:10:10 target's own)
            return true;
        }
        if (t.kind == 4 && (t.image_format == 6 || t.image_format == 8)) { // (16:16:16:16 as it is: n / (2^16 - 1), or signed / (2^15 - 1))
            from.source = 3, from.decoded_flags = 64, from.decoded_scale = 1.0f, from.decoded_kind = t.image_format == 8 ? 2 : 1;
            return true;
        }
        if (!plain || !(t.image_format == 3 || (t.image_format == 2 && t.kind == 3 && t.texel_log2 == 2)) || !((t.kind >= 5 && t.kind <= 7) || (t.kind == 3 && t.texel_log2 >= 2))) return false;
        from.source = 3, from.decoded_flags = 64, from.decoded_scale = 1.0f / t.scale;
        from.decoded_kind = t.kind == 5 ? 4 : t.kind == 6 ? 8 : t.kind == 7 ? 9 : 1;
        if (t.kind == 3 && t.texel_log2 == 2) from.decoded_flags |= 16;
        return true;
    };
    // A copy just made or carried on for a resolve or a kept memory export, as [base, base + size): pages the CPU had taken back
    // from the ones it carries on, RAM's bytes over the copy's (after everything before it in the batch that reads the copy).
    const auto lay_taken = [&](const X::render_command &c, const gpu_memory &m, u32 base, u32 size) {
        if (c.rare().taken_pages.empty()) return;
        memory_barrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        for (const auto &p : c.rare().taken_pages) {
            const u64 b = std::max<u64>(p.address, base), e = std::min<u64>(u64{p.address} + p.bytes.size(), u64{base} + size) & ~u64{3};
            if (e > b) vkCmdUpdateBuffer(cb, m.bytes.handle, b - base, e - b, p.bytes.data() + (b - p.address));
        }
        memory_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    };
    // Its pages' record, for take_back: the joined copies' carried over (their bytes in the new copy once this batch is done),
    // the written range's own pages new.
    const auto note_copy = [&](u64 serial, const gpu_memory &m, const std::vector<std::pair<u32, gpu_memory>> &joined, u32 base, u32 size, u32 dest, u32 need) {
        const std::lock_guard held(kept_lock);
        kept_copy k;
        k.size = size;
        k.bytes = m.bytes;
        const size_t pages = ((u64{base} + size - 1) >> 12) - (base >> 12) + 1;
        const bool in_place = joined.size() == 1 && joined[0].second.bytes.handle == m.bytes.handle;
        // Written where it lay, over the same range: its record stands but for the written range's pages (made anew, page by
        // page, for each resolve into a large copy: 4% of the render worker's time in Far Cry 3 on a Steam Deck).
        if (const auto was = in_place && joined[0].first == base ? kept_copies.find(base) : kept_copies.end(); was != kept_copies.end() && was->second.pages.size() == pages) {
            k.pages = std::move(was->second.pages);
            kept_copies.erase(was);
        }
        k.pages.resize(pages);
        for (const auto &[b, old] : joined)
            if (const auto was = kept_copies.find(b); was != kept_copies.end()) {
                for (size_t i = 0; i < was->second.pages.size(); ++i) {
                    const auto &from = was->second.pages[i];
                    auto &to = k.pages[(b >> 12) - (base >> 12) + i];
                    to.serial = std::max(to.serial, from.serial);
                    to.ready = in_place ? from.ready : m.writer;
                    to.taken |= from.taken;
                }
                kept_copies.erase(was);
            }
        kept_copies.erase(base);
        if (m.kept && size) {
            const u64 end = std::min<u64>(u64{dest} + std::max(need, 1u), u64{base} + size);
            for (u64 page = dest >> 12; page <= (end - 1) >> 12; ++page)
                k.pages[page - (base >> 12)] = {serial, m.writer, false};
            kept_copies.emplace(base, std::move(k));
        }
    };
    // A resolve's conversion as xenos_resolve.comp takes it: its rectangle, the destination's layout and what is done to a pixel (not
    // where it is read from, nor where the destination lies in a copy or an image). `float32`: the target's pixels four 32-bit floats.
    const auto conversion_of = [&](const X::render_command &c, bool float32, bool depth) {
        const u32 info = c.reg(CTX::RB_COPY_DEST_INFO);
        resolve_push push{};
        push.rect_x = c.rect_x;
        push.rect_y = c.rect_y;
        push.rect_w = c.rect_w;
        push.rect_h = c.rect_h;
        push.pitch = c.reg(CTX::RB_COPY_DEST_PITCH) & 0x3fff;
        push.mode = info & 3;
        push.flags = (info >> 24) & 1;
        push.scale = std::ldexp(1.0f, static_cast<i32>(info << 10) >> 26);
        const u32 sf = (c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf;
        if (depth) {
            push.kind = 5;
            push.flags |= (depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT ? 2u : 0u) | (((c.reg(CTX::RB_DEPTH_INFO) >> 16) & 1) ? 4u : 0u);
        } else if (sf == 0xe && ((info >> 7) & 0x3f) == 30) {
            push.kind = 6;
        } else if (sf == 0xf) {
            push.kind = 14; // 32:32 float into 32:32, 32 or 16:16 float (the format in flags bits 8-13)
            push.flags |= ((info >> 7) & 0x3f) << 8;
        } else if ((sf == 0 || sf == 1) && (((info >> 7) & 0x3f) == 3 || ((info >> 7) & 0x3f) == 4 || ((info >> 7) & 0x3f) == 5 ||
                                            ((info >> 7) & 0x3f) == 10 || ((info >> 7) & 0x3f) == 15 || ((info >> 7) & 0x3f) == 7)) {
            push.kind = 12; // 8:8:8:8 into a 16-bit packed format or 2:10:10:10 (the format in flags bits 8-13)
            push.flags |= ((info >> 7) & 0x3f) << 8;
        } else if ((sf == 0 || sf == 1) && ((info >> 7) & 0x3f) == 2) {
            push.kind = 13; // 8:8:8:8 into 8 (its red byte)
        } else if ((info & 8) && (sf == 0 || sf == 1 || sf == 0xe)) {
            // Into a 3D texture's slice (xenos_draw.cpp): the word as it is, by the 3D layout from the
            // group's base, the slice in the group in flags bits 14-15.
            push.flags |= 0x10000u | ((info >> 4) & 3u) << 14 | ((info >> 6) & 1u) << 17;
        } else if (sf == 2 || sf == 3 || sf == 4 || sf == 5 || sf == 6 || sf == 7 || sf == 0xc) {
            const u32 format = (info >> 7) & 0x3f, number = (info >> 13) & 7;
            push.kind = format == 7 ? 4 : format == 6 ? 7 : format == 16 ? 8 : format == 17 ? 9 : format == 32 || format == 31 || format == 30 ? 3
                      : number == 3 ? 11 : number == 2 ? 10 : number == 1 ? 2 : 1;
            if (format == 25 || format == 31) push.flags |= 16u; // two components, 32 bits a texel
            if (format == 30 || format == 24) push.flags |= 32u; // red alone, 16 bits a texel
            if (sf == 2) push.flags |= 8u; // its pixels 10:10:10:2 words, not halves
            if (float32) push.flags |= 64u; // its pixels four 32-bit floats
        }
        return push;
    };
    // A resolve's rectangle encoded into its destination's GPU copy (made from the captured bytes,
    // or carried on from the pending resolves' before it: render_command::chain), as retire writes
    // it into RAM. After its readback's copy, which it reads.
    // `picture_out`: a depth resolve's picture (in GENERAL), written with the bytes: encoded at once.
    const auto encode_resolve = [&](const X::render_command &c, pending_resolve &r, bool depth, const direct_source *direct = nullptr,
                                    VkImageView picture_out = VK_NULL_HANDLE, u32 picture_out_at = 0) -> bool {
        const u32 dest = c.memory[0].address, need = c.dest_extent;
        std::vector<std::pair<u32, gpu_memory>> joined;
        const auto [lo, hi] = place_resolve(memories, dest, need, c.chain, joined);
        const u32 base = static_cast<u32>(lo), size = static_cast<u32>(hi - lo);
        // XBOX360_ENCODE_LOG=address (a debugging aid): each resolve into that destination, how its GPU copy is placed.
        if (static const char *log_at = test_env("XBOX360_ENCODE_LOG"); log_at && std::strtoul(log_at, nullptr, 16) == dest) {
            std::fprintf(stderr, "[xenos encode log] batch %llu: resolve into %08x (%u bytes, captured %zu, depth %d, info %08x): chain %d keep %d; copy %08x+%x written %llu; joined:",
                         static_cast<unsigned long long>(batch_number), dest, need, c.memory.empty() ? size_t{0} : c.memory[0].bytes.size(), int(depth),
                         c.reg(CTX::RB_COPY_DEST_INFO), int(c.chain), int(c.keep), base, size, static_cast<unsigned long long>(memory_writes + 1));
            for (const auto &[b, old] : joined)
                std::fprintf(stderr, " %08x+%x (kept %d, put off %zu)", b, old.size, int(old.kept), old.pending.size());
            std::fprintf(stderr, "\n");
        }
        // (By name: filled in by position, a field added in the middle had turned `kept` off, and the boot's check E74.)
        gpu_memory m{.size = size, .written = ++memory_writes, .serial = c.serial, .recorded = c.recorded_tick, .kept = c.keep};
        for (const auto &[b, old] : joined)
            if (old.recorded && (!m.recorded || old.recorded < m.recorded)) m.recorded = old.recorded;
        if (c.chain && joined.size() == 1 && joined[0].first == base && joined[0].second.size == size) {
            // Within the one copy it carries on: written in place.
            dest_left_in_place += c.dest_left;
            m.bytes = joined[0].second.bytes;
            m.serial = std::max(m.serial, joined[0].second.serial);
            m.kept |= joined[0].second.kept;
            m.pending = std::move(joined[0].second.pending);
        } else {
            // A new copy: the captured bytes, the joined copies' own over them (the newest last);
            // those it replaces freed once this batch (and so every one before) retires.
            if (!make_buffer(std::max<VkDeviceSize>(size, 4), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, m.bytes)) {
                for (auto &[b, old] : joined) memories[b] = std::move(old);
                return false;
            }
            // (The capture and the joined copies together cover the union: each overlaps it.) None
            // captured where the rectangle covers it all.
            if (c.memory[0].bytes.size() == need) {
                std::memcpy(static_cast<u8 *>(m.bytes.mapped) + (dest - base), c.memory[0].bytes.data(), need);
                vmaFlushAllocation(vk->allocator, m.bytes.allocation, 0, VK_WHOLE_SIZE);
            } else if (c.dest_left && memory && memory->ram && u64{dest} + need <= memory->ram_size) {
                // Left by the command processor for an in-place write, and this is a new copy: RAM's bytes now (the
                // destination's pages are kept from the CPU). Not expected often: said, and counted.
                if (dest_left_read++ < 8)
                    std::fprintf(stderr, "xenos renderer: a resolve into %08x+%x was left to its copy and makes a new one (%08x+%x of %zu joined): its "
                                         "old bytes read from RAM\n", dest, need, base, static_cast<u32>(size), joined.size());
                std::memcpy(static_cast<u8 *>(m.bytes.mapped) + (dest - base), memory->ram + dest, need);
                vmaFlushAllocation(vk->allocator, m.bytes.allocation, 0, VK_WHOLE_SIZE);
            }
            // The joined copies' put-off encodes run first (their bytes are copied below). Carried on (chain): all their
            // bytes over the captured ones. Not carried on: its own extent is the capture's (or, where none was captured,
            // the rectangle's alone), but the union reaches past it where a joined copy was larger, and those bytes are the
            // joined copies' still: carried over outside its extent, their encodes run, not dropped. (Far Cry 3: its
            // two 1280x720 surfaces at 147c0000 and 14b58000 had been joined end to end into one copy; the depth resolved
            // into the first, 704 rows, no longer reaches the second, so a resolve into the second went on unchained and
            // dropped the copy, the depth's put-off encodes with it: the post passes read zeros for depth.)
            // Not those whose bytes do not outlive this resolve: one writing only within its own extent (not carried on:
            // none of those bytes are carried over), or (carried on) one this resolve writes every texel of.
            const u64 own_lo = dest, own_hi = u64{dest} + need;
            const u32 own_info = c.reg(CTX::RB_COPY_DEST_INFO), own_pitch = c.reg(CTX::RB_COPY_DEST_PITCH) & 0x3fff;
            for (auto &[b, old] : joined) {
                std::erase_if(old.pending, [&](deferred_encode &e) {
                    const bool dead = c.chain ? e.dest == dest && e.pitch == own_pitch && e.info == own_info && e.rect_x >= c.rect_x && e.rect_y >= c.rect_y &&
                                                    e.rect_x + e.rect_w <= c.rect_x + c.rect_w && e.rect_y + e.rect_h <= c.rect_y + c.rect_h
                                              : e.extent && e.dest >= own_lo && u64{e.dest} + e.extent <= own_hi;
                    if (dead) {
                        if (e.pixels.handle) made.buffers.push_back(e.pixels);
                        if (e.stencil.handle) made.buffers.push_back(e.stencil);
                        ++encodes_dropped;
                    }
                    return dead;
                });
                if (!flush_encodes(cb, slot.pool, made, old, false)) return false;
            }
            if (!joined.empty())
                memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
            for (size_t k = 0; k < joined.size(); ++k) {
                auto &[b, old] = joined[k];
                // Later copies over earlier ones where they overlap: one copy a time, ordered.
                if (k) memory_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                if (c.chain) {
                    const VkBufferCopy region{0, b - base, old.size};
                    vkCmdCopyBuffer(cb, old.bytes.handle, m.bytes.handle, 1, &region);
                } else {
                    // Its parts before and after the resolve's own extent.
                    VkBufferCopy parts[2];
                    u32 count = 0;
                    const u64 ob = b, oe = u64{b} + old.size;
                    if (ob < own_lo) parts[count++] = {0, ob - base, std::min(oe, own_lo) - ob};
                    if (oe > own_hi) {
                        const u64 from = std::max(ob, own_hi);
                        parts[count++] = {from - ob, from - base, oe - from};
                    }
                    // Each within the new copy (place_resolve's region holds every joined copy): checked, as a copy past a
                    // buffer's end faults the GPU on Metal.
                    for (u32 i = 0; i < count; ++i)
                        if (parts[i].dstOffset + parts[i].size > size || parts[i].srcOffset + parts[i].size > old.size) {
                            std::fprintf(stderr, "xenos renderer: a resolve's carried-over bytes (%08x+%x of a copy at %08x+%x) lie outside its new copy %08x+%x\n",
                                         static_cast<u32>(base + parts[i].dstOffset), static_cast<u32>(parts[i].size), b, old.size, base, size);
                            return false;
                        }
                    if (count) vkCmdCopyBuffer(cb, old.bytes.handle, m.bytes.handle, count, parts);
                }
                m.serial = std::max(m.serial, old.serial);
                m.kept |= old.kept;
                made.buffers.push_back(old.bytes);
            }
        }
        m.writer = submissions + 1; // the batch being recorded
        memories[base] = m;
        lay_taken(c, m, base, size);
        note_copy(c.serial, m, joined, base, size, dest, need);
        const u32 info = c.reg(CTX::RB_COPY_DEST_INFO);
        resolve_push push = conversion_of(c, r.float32, depth);
        push.memory_bytes = need;
        push.dest_offset = dest - base;
        push.picture_at = picture_out ? picture_out_at : direct ? direct->picture_at : 0;
        if (direct && direct->decoded) push.kind = direct->decoded_kind, push.flags = direct->decoded_flags, push.scale = direct->decoded_scale;
        // XBOX360_DECODE_DUMP's address: a depth resolve into it, its read-out depth (as floats or words) dumped too
        // (numbered from 901000000), with the destination copy's bytes there before the encode (902000000+).
        if (static const char *dd = test_env("XBOX360_DECODE_DUMP"); dd && depth && std::strtoul(dd, nullptr, 16) == dest) {
            static u32 depth_dumps = 0;
            const std::string trigger = [&] {
                const std::string a(dd);
                const size_t one = a.find(','), two = one == std::string::npos ? one : a.find(',', one + 1);
                return one == std::string::npos ? std::string() : a.substr(one + 1, two == std::string::npos ? std::string::npos : two - one - 1);
            }();
            bool armed = trigger.empty();
            if (!armed) if (FILE *t = std::fopen(trigger.c_str(), "rb")) std::fclose(t), armed = true;
            if (armed && depth_dumps < 6 && r.readback.handle && r.readback.size >= VkDeviceSize{4} * c.rect_w * c.rect_h) {
                in_flight::target_dump t;
                t.draw = 901000000 + depth_dumps;
                if (make_buffer(VkDeviceSize{4} * c.rect_w * c.rect_h, VK_BUFFER_USAGE_TRANSFER_DST_BIT, t.colour)) {
                    t.colour_width = c.rect_w, t.colour_height = c.rect_h, t.colour_f32 = false;
                    memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
                    const VkBufferCopy all{0, 0, VkDeviceSize{4} * c.rect_w * c.rect_h};
                    vkCmdCopyBuffer(cb, r.readback.handle, t.colour.handle, 1, &all);
                    std::fprintf(stderr, "[xenos renderer] depth resolve dump %u: into %08x, rect %u,%u %ux%u, host float %d, batch %llu, command serial %llu\n",
                                 t.draw, dest, c.rect_x, c.rect_y, c.rect_w, c.rect_h, int(depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT),
                                 static_cast<unsigned long long>(batch_number), static_cast<unsigned long long>(c.serial));
                    slot.dumps.push_back(std::move(t));
                    ++depth_dumps;
                }
            }
        }
        gpu_memory &mem = memories[base];
        // A put-off encode all of whose bytes this resolve writes is dropped: one into the same destination with the same
        // pitch and texel size (the same texels at the same bytes, whatever the formats), its rectangle within this one's
        // (of a 3D texture, the same slice too: the four slices of a group share the destination's address, the slice
        // in RB_COPY_DEST_INFO bits 4-6);
        // or one wholly within the 32x32 tiles this resolve fills (a tiled surface's tiles run row by row from its
        // start: `full` bytes where the rectangle is the surface's whole width from its origin). Tiles of 16-bit texels
        // lie two to a 4 KB block, each in alternate KBs of it, and of 8-bit texels four to a block: whole blocks only.
        const u32 own_log2 = X::texel_bytes_log2((info >> 7) & 0x3f);
        const u64 own_tiles = u64{c.rect_h / 32} * (push.pitch / 32);
        const u64 full = !(info & 8) && !c.rect_x && !c.rect_y && !(push.pitch & 31) && c.rect_w == push.pitch && !(own_tiles & ((4u >> std::min(own_log2, 2u)) - 1))
                             ? (own_tiles * 1024) << own_log2
                             : 0;
        std::erase_if(mem.pending, [&](deferred_encode &e) {
            const bool covered = (e.dest == dest && e.pitch == push.pitch && !((e.info ^ info) & 0x78) && X::texel_bytes_log2((e.info >> 7) & 0x3f) == own_log2 &&
                                  e.rect_x >= c.rect_x && e.rect_y >= c.rect_y && e.rect_x + e.rect_w <= c.rect_x + c.rect_w && e.rect_y + e.rect_h <= c.rect_y + c.rect_h) ||
                                 (full && e.extent && e.dest >= dest && u64{e.dest} + e.extent <= u64{dest} + full);
            if (covered) {
                if (e.pixels.handle) made.buffers.push_back(e.pixels);
                if (e.stencil.handle) made.buffers.push_back(e.stencil);
                ++encodes_dropped;
            }
            return covered;
        });
        // Of those it writes over in part the tiles it writes whole are dropped (drop_pages). A 2D surface of 32-bit texels or wider
        // from a page's start: each tile is whole pages of its own.
        const bool paged = own_log2 >= 2 && !(info & 8) && !(dest & 0xfff) && c.rect_w && c.rect_h;
        page_ranges written_whole, written;
        if (paged) {
            const u64 across = (push.pitch + 31) / 32, each = u64{1} << (own_log2 - 2);
            const u32 x0 = c.rect_x / 32, x1 = (c.rect_x + c.rect_w + 31) / 32, f0 = (c.rect_x + 31) / 32, f1 = std::max(f0, (c.rect_x + c.rect_w) / 32);
            const auto add = [](page_ranges &to, u64 first, u64 last) {
                if (first >= last) return;
                if (!to.empty() && to.back().second == first) to.back().second = last;
                else to.emplace_back(first, last);
            };
            for (u32 y = c.rect_y / 32; y * 32 < c.rect_y + c.rect_h; ++y) {
                const u64 row = (dest >> 12) + y * across * each;
                add(written, row + x0 * each, row + x1 * each);
                if (y * 32 >= c.rect_y && y * 32 + 32 <= c.rect_y + c.rect_h) add(written_whole, row + f0 * each, row + f1 * each);
            }
        } else if (full && !(dest & 0xfff)) written_whole.emplace_back(dest >> 12, (u64{dest} + full) >> 12);
        drop_pages(mem, written_whole);
        if (direct && direct->dead) {
            ++resolves_dead;
            return true;
        }
        if ((!direct || direct->put_off) && !picture_out && lazy_encodes && c.keep && !c.encode_now && !c.traced && !verify_encode) {
            // Kept: put off until something reads the copy. Past 8 on one copy that hold pixels of their own meanwhile (a
            // buffer, or a picture since remade) they run; one that reads its destination's picture as it is holds nothing.
            // One left that reads this destination's picture runs before this resolve's pixels go into the picture (the
            // callers copy them there after this).
            // (The same layout: none. What it reads of this resolve's pixels it writes where this resolve's own encode
            // writes them after it. Another slice of a 3D texture is another layout: the picture is the group's.)
            const VkImageView own_picture = direct ? direct->view : VK_NULL_HANDLE;
            const bool reads_picture = own_picture && std::ranges::any_of(mem.pending, [&](const deferred_encode &e) {
                return e.picture == own_picture && (e.pitch != push.pitch || X::texel_bytes_log2((e.info >> 7) & 0x3f) != own_log2 || ((e.info ^ info) & 0x78));
            });
            if (reads_picture && !flush_encodes(cb, slot.pool, made, mem, false, dest, u64{dest} + need)) return false;
            // XBOX360_ENCODES_HELD=n (a test's): past n of any kind.
            static const size_t most = test_env("XBOX360_ENCODES_HELD") ? std::strtoul(test_env("XBOX360_ENCODES_HELD"), nullptr, 0) : 0;
            // (The parts of one count once.)
            const auto holds = [&](const deferred_encode &e) {
                if (&e != mem.pending.data() && e.picture && (&e - 1)->picture == e.picture) return false;
                return e.pixels.handle || std::ranges::any_of(parked_pictures, [&](const picture &p) { return p.img.view == e.picture; });
            };
            const size_t holding = most ? mem.pending.size() : static_cast<size_t>(std::ranges::count_if(mem.pending, holds));
            if ((holding >= (most ? most : 8) || mem.pending.size() >= 128) && !flush_encodes(cb, slot.pool, made, mem, false)) return false;
            deferred_encode e;
            e.pixels = r.readback;
            e.stencil = r.stencil;
            r.readback = {};
            r.stencil = {};
            if (direct) e.picture = direct->view, e.words = direct->words, push.source = direct->source, ++encodes_pictured;
            e.as_is = e.picture && !e.words && !push.kind && !push.source && !(push.flags & ~1u), e.swapped = push.flags & 1u;
            std::memcpy(e.push.data(), &push, sizeof push);
            e.groups_x = (c.rect_w + 7) / 8;
            e.groups_y = (c.rect_h + 7) / 8;
            e.dest = dest;
            e.extent = need;
            e.pitch = push.pitch;
            e.info = info;
            e.rect_x = c.rect_x, e.rect_y = c.rect_y, e.rect_w = c.rect_w, e.rect_h = c.rect_h;
            e.picture_x = push.picture_at & 0xffff, e.picture_y = push.picture_at >> 16;
            mem.pending.push_back(std::move(e));
            ++encodes_deferred;
            // Its pages' bytes are not there until it runs (after any flush above, which readies the pages before it).
            const std::lock_guard held(kept_lock);
            if (const auto k = kept_copies.find(base); k != kept_copies.end())
                mark_put_off(mem, k->second, base, dest >> 12, ((u64{dest} + std::max(need, 1u) - 1) >> 12) + 1);
            return true;
        }
        // Encoded now: after the copy's put-off ones that write its pages (whole pages: theirs are marked as there with
        // this batch).
        // (Where its tiles are pages: those it writes alone. What it writes whole has been dropped, but for what cannot be cut. The
        // others in its extent stay put off, and marked so.)
        if (!paged) written.emplace_back(dest >> 12, (u64{dest} + need + 0xfff) >> 12);
        for (const auto &[first, last] : written)
            if (!flush_encodes(cb, slot.pool, made, mem, false, first << 12, last << 12)) return false;
        if (paged && !mem.pending.empty()) {
            const std::lock_guard held(kept_lock);
            if (const auto k = kept_copies.find(base); k != kept_copies.end())
                mark_put_off(mem, k->second, base, dest >> 12, ((u64{dest} + std::max(need, 1u) - 1) >> 12) + 1);
        }
        VkDescriptorSet set = VK_NULL_HANDLE;
        const VkDescriptorImageInfo picture_image{VK_NULL_HANDLE, picture_out, VK_IMAGE_LAYOUT_GENERAL};
        if (direct) {
            set = direct_set(picture_out ? resolve_picture_set_layout : resolve_direct_set_layout, {});
            if (!set) return false;
            const VkDescriptorImageInfo images[2] = {{vk->sampler_nearest, direct->view, direct->layout},
                                                     {vk->sampler_nearest, direct->stencil ? direct->stencil : direct->view, direct->layout}};
            const VkDescriptorBufferInfo bytes{memories[base].bytes.handle, 0, VK_WHOLE_SIZE};
            const VkWriteDescriptorSet writes[4] = {
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &images[0], nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &images[1], nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bytes, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &picture_image, nullptr, nullptr}};
            vkUpdateDescriptorSets(device, picture_out ? 4 : 3, writes, 0, nullptr);
            push.source = direct->source;
        } else if (picture_out) {
            set = direct_set(resolve_buffers_picture_set_layout, {});
            if (!set) return false;
            const VkDescriptorBufferInfo buffers[3] = {{r.readback.handle, 0, VK_WHOLE_SIZE},
                                                       {r.stencil.handle ? r.stencil.handle : dummy_vertices.handle, 0, VK_WHOLE_SIZE},
                                                       {memories[base].bytes.handle, 0, VK_WHOLE_SIZE}};
            const VkWriteDescriptorSet writes[4] = {
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buffers[0], nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buffers[1], nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buffers[2], nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &picture_image, nullptr, nullptr}};
            vkUpdateDescriptorSets(device, 4, writes, 0, nullptr);
        } else {
            set = compute_set(resolve_set_layout, {r.readback.handle, r.stencil.handle ? r.stencil.handle : dummy_vertices.handle, memories[base].bytes.handle});
            if (!set) return false;
        }
        memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        // (A picture's: a depth resolve's, `direct->pipeline` 2 or 3.)
        const VkPipelineLayout own_layout = picture_out ? (direct ? resolve_picture_layout : resolve_buffers_picture_layout)
                                                        : direct ? resolve_direct_layout : resolve_layout;
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE,
                          picture_out ? (direct ? resolve_picture_pipelines[direct->pipeline & 1] : resolve_buffers_picture_pipeline)
                                      : direct ? resolve_direct_pipelines[direct->pipeline] : resolve_pipeline);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, own_layout, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cb, own_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
        vkCmdDispatch(cb, (c.rect_w + 7) / 8, (c.rect_h + 7) / 8, 1);
        ++recording_makeup[6];
        if (picture_out) ++depth_pictures_written;
        if (encode_census) {
            ++census_encodes;
            if (c.keep) {
                ++census_kept;
                const encode_mark mark{dest + need, push.pitch, info, c.rect_x, c.rect_y, c.rect_w, c.rect_h, false};
                const auto old = encode_marks.find(dest);
                if (old != encode_marks.end() && !old->second.read && old->second.end == mark.end && old->second.pitch == mark.pitch &&
                    old->second.info == mark.info && old->second.rx == mark.rx && old->second.ry == mark.ry && old->second.rw == mark.rw &&
                    old->second.rh == mark.rh)
                    ++census_dead;
                encode_marks[dest] = mark;
            } else {
                encode_marks.erase(dest);
            }
        }
        // The bytes of the macro tiles the rectangle reaches (each 32x32 texels, contiguous, in
        // row-major order: xenos_tiling.h), read back for retire, which then converts nothing (a
        // traced resolve's pictures come from its pixels: the CPU's path).
        if (!c.traced && encoded_readback && !c.keep) {
            // The destination format's texel, as store_encoded writes them (two bytes the 16-bit
            // formats, one the 8-bit, eight 16:16:16:16 and 32:32). It had been taken from the
            // encoding's kind (eight for kinds 1-3, else four), which is not the destination's for
            // 16:16 and 16 float (kind 3), the packed 16-bit formats (12), 8 (13), 32:32 (14) or
            // 16:16 (1, 2): the range read back missed macro tiles of the rectangle, which kept
            // their old bytes in RAM (Deus Ex's full-screen colour flashes, 2026-12-12).
            const u32 log2b = X::texel_bytes_log2((info >> 7) & 0x3f), tile = 1024u << log2b;
            const u32 per_row = ((push.pitch + 31) & ~31u) >> 5;
            const u32 lo = ((c.rect_x >> 5) + (c.rect_y >> 5) * per_row) * tile;
            const u32 hi = std::min(need, (((c.rect_x + c.rect_w - 1) >> 5) + ((c.rect_y + c.rect_h - 1) >> 5) * per_row + 1) * tile);
            if (c.rect_w && c.rect_h && hi > lo && make_buffer(hi - lo, VK_BUFFER_USAGE_TRANSFER_DST_BIT, r.encoded)) {
                const VkBufferCopy region{dest - base + lo, 0, hi - lo};
                if (verify_encode) {
                    // Compared with the CPU's conversion of this resolve's own pixels: read now.
                    memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
                    vkCmdCopyBuffer(cb, memories[base].bytes.handle, r.encoded.handle, 1, &region);
                } else {
                    readback_copies.push_back({memories[base].bytes.handle, r.encoded.handle, region});
                }
                r.encoded_from = lo;
            }
        }
        return true;
    };
    // XBOX360_DECODED_RESOLVES=2 (decoded_check): a texture a resolve has just written, its bytes made from the target beside it.
    const auto check_texture = [&](const X::render_command &c, const pending_decode &d, const direct_source *back) -> bool {
        const bool exact = back != nullptr;
        const auto home = memories.find(d.base);
        if (home == memories.end()) return true;
        const gpu_memory &m = home->second;
        const u32 need = c.dest_extent;
        const VkDeviceSize texels = VkDeviceSize{c.rect_w} * c.rect_h * host_bytes(d.img.format);
        struct {
            buffer bytes, back, texture, decoded;
        } b;
        image again;
        constexpr VkBufferUsageFlags COPIED = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (!make_buffer(need, COPIED, b.bytes) || !make_buffer(need, COPIED | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, b.back) || !make_buffer(texels, COPIED, b.texture) ||
            !make_buffer(texels, COPIED, b.decoded) ||
            !make_image(d.push.width, d.rows, d.img.format, VK_SAMPLE_COUNT_1_BIT,
                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, again))
            return false;
        made.images.push_back(again);
        constexpr VkPipelineStageFlags COMPUTE = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, TRANSFER = VK_PIPELINE_STAGE_TRANSFER_BIT;
        memory_barrier(COMPUTE, VK_ACCESS_SHADER_WRITE_BIT, COMPUTE | TRANSFER, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
        const VkBufferCopy all{c.memory[0].address - d.base, 0, need};
        const u32 x = d.at_x + c.rect_x, y = d.at_y + c.rect_y; // the rectangle's place in the texture
        vkCmdCopyBuffer(cb, m.bytes.handle, b.bytes.handle, 1, &all);
        vkCmdCopyBuffer(cb, m.bytes.handle, b.back.handle, 1, &all);
        memory_barrier(TRANSFER, VK_ACCESS_TRANSFER_WRITE_BIT, COMPUTE, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        if (exact) {
            // As the encode put off would (flush_encodes), over a copy of the same bytes.
            resolve_push push = conversion_of(c, false, false);
            push.memory_bytes = need, push.source = back->source, push.picture_at = d.at_x | d.at_y << 16;
            push.kind = back->decoded_kind, push.flags = back->decoded_flags, push.scale = back->decoded_scale;
            const VkDescriptorSet set = direct_set(resolve_direct_set_layout, {});
            if (!set) return false;
            const VkDescriptorImageInfo from{vk->sampler_nearest, d.words ? d.words : d.img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            const VkDescriptorBufferInfo to{b.back.handle, 0, VK_WHOLE_SIZE};
            VkWriteDescriptorSet writes[3]{};
            for (u32 i = 0; i < 3; ++i)
                writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1, i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                             i < 2 ? &from : nullptr, i < 2 ? nullptr : &to, nullptr};
            vkUpdateDescriptorSets(device, 3, writes, 0, nullptr);
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, d.words ? words_pipeline : resolve_direct_pipelines[0]);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, resolve_direct_layout, 0, 1, &set, 0, nullptr);
            vkCmdPushConstants(cb, resolve_direct_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
            vkCmdDispatch(cb, (c.rect_w + 7) / 8, (c.rect_h + 7) / 8, 1);
        }
        {
            // As a decode of the bytes would (decode_textures).
            untile_push push = d.push;
            push.memory_bytes = m.size, push.origin_x = x, push.origin_y = y;
            const VkDescriptorSet set = direct_set(untile_direct_set_layout, {});
            if (!set) return false;
            const VkDescriptorBufferInfo from{m.bytes.handle, 0, VK_WHOLE_SIZE};
            const VkDescriptorImageInfo to{VK_NULL_HANDLE, again.view, VK_IMAGE_LAYOUT_GENERAL};
            const VkWriteDescriptorSet writes[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &from, nullptr},
                                                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &to, nullptr, nullptr}};
            vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
            image_barrier(cb, again.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, COMPUTE);
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, untile_direct_pipeline);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, untile_direct_layout, 0, 1, &set, 0, nullptr);
            vkCmdPushConstants(cb, untile_direct_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
            vkCmdDispatch(cb, (c.rect_w + 7) / 8, (c.rect_h + 7) / 8, 1);
            image_barrier(cb, again.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, COMPUTE, TRANSFER);
        }
        image_barrier(cb, d.img.handle, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                      SAMPLING_STAGES, TRANSFER);
        const VkBufferImageCopy rect{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {static_cast<i32>(x), static_cast<i32>(y), 0}, {c.rect_w, c.rect_h, 1}};
        vkCmdCopyImageToBuffer(cb, d.img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b.texture.handle, 1, &rect);
        vkCmdCopyImageToBuffer(cb, again.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b.decoded.handle, 1, &rect);
        image_barrier(cb, d.img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT, TRANSFER,
                      SAMPLING_STAGES);
        memory_barrier(COMPUTE | TRANSFER, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
        slot.on_retire.push_back([this, b, need, texels, exact, dest = c.memory[0].address, info = c.reg(CTX::RB_COPY_DEST_INFO), kind = d.push.kind, step = host_bytes(d.img.format)]() mutable {
            size_t first = 0; // where the last comparison's first difference lies
            const auto differ = [&](const buffer &x, const buffer &y, size_t bytes, size_t unit) {
                vmaInvalidateAllocation(vk->allocator, x.allocation, 0, VK_WHOLE_SIZE);
                vmaInvalidateAllocation(vk->allocator, y.allocation, 0, VK_WHOLE_SIZE);
                const u8 *p = static_cast<const u8 *>(x.mapped), *q = static_cast<const u8 *>(y.mapped);
                u64 n = 0;
                for (size_t i = 0; i + unit <= bytes; i += unit)
                    if (std::memcmp(p + i, q + i, unit) && !n++) first = i;
                return n;
            };
            const u64 words = exact ? differ(b.bytes, b.back, need, 4) : 0, wrong = differ(b.texture, b.decoded, static_cast<size_t>(texels), step);
            if (exact) checked_words += need / 4, checked_words_wrong += words;
            checked_texels += texels / step, checked_texels_wrong += wrong;
            if (static u32 said = 0; (words || wrong) && said++ < 20) {
                u32 own[4]{}, usual[4]{};
                if (wrong) std::memcpy(own, static_cast<const u8 *>(b.texture.mapped) + first, std::min<size_t>(step, 16)), std::memcpy(usual, static_cast<const u8 *>(b.decoded.mapped) + first, std::min<size_t>(step, 16));
                std::fprintf(stderr, "[xenos renderer] a texture written by a resolve into %08x (info %08x, decode %u): %llu words of its bytes and %llu texels differ from the usual ones; "
                                     "the first texel %08x %08x %08x %08x, usually %08x %08x %08x %08x\n",
                             dest, info, kind, static_cast<unsigned long long>(words), static_cast<unsigned long long>(wrong), own[0], own[1], own[2], own[3], usual[0], usual[1], usual[2], usual[3]);
            }
            for (buffer *f : {&b.bytes, &b.back, &b.texture, &b.decoded}) free_buffer(*f);
        });
        return true;
    };
    // A draw's pending textures decoded from their GPU copies into their images (outside a pass).
    const auto decode_textures = [&](std::vector<pending_decode> &list) -> bool {
        std::erase_if(list, [&](const pending_decode &d) {
            textures_by_resolve_left += d.by_resolve && !d.done;
            return d.done;
        });
        // Linked textures cut from their pictures: copied (no decode).
        bool any_decode = false;
        for (auto &d : list) {
            if (!d.crop_from) {
                any_decode = true;
                continue;
            }
            image_barrier(cb, d.crop_from, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                          VK_ACCESS_TRANSFER_READ_BIT, SAMPLING_STAGES | VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT);
            image_barrier(cb, d.img.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                          VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkImageCopy region{};
            region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.extent = {d.crop_w, d.crop_h, 1};
            vkCmdCopyImage(cb, d.crop_from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            image_barrier(cb, d.crop_from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
                          VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, SAMPLING_STAGES);
            image_barrier(cb, d.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                          VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, SAMPLING_STAGES);
        }
        if (!any_decode) return true;
        // The copies read: their put-off encodes first.
        for (auto &d : list) {
            if (d.crop_from) continue;
            if (const auto m = memories.find(d.base); m != memories.end()) {
                // (What the decode reads of the copy: its surfaces' whole tiles, each face a stride on. All of it for one
                // read another way: a volume's, or from a seed.)
                const bool all = d.seed.handle || d.push.tiled == 2;
                const u64 from = u64{d.base} + d.push.offset;
                const u64 bytes = u64{std::max(d.push.faces, 1u) - 1} * d.push.stride + ((u64{(d.push.pitch + 31) & ~31u} * ((d.rows + 31) & ~31u)) << d.push.texel_log2);
                // (One brought up to date in part: the tiles of its parts alone, row by row.)
                if (!all && d.again && d.push.faces <= 1 && d.push.texel_log2 >= 2 && !d.parts.empty()) {
                    const u64 tile = u64{1024} << d.push.texel_log2, across = (d.push.pitch + 31) / 32;
                    for (const VkRect2D &p : d.parts) {
                        const u64 x = static_cast<u32>(p.offset.x) / 32, wide = (static_cast<u32>(p.offset.x) + p.extent.width + 31) / 32 - x;
                        const u64 y0 = static_cast<u32>(p.offset.y) / 32, y1 = (static_cast<u32>(p.offset.y) + p.extent.height + 31) / 32, step = wide >= across ? y1 - y0 : 1;
                        for (u64 y = y0; y < y1; y += step)
                            if (const u64 at = from + (y * across + x) * tile; !flush_encodes(cb, slot.pool, made, m->second, true, at, at + (step > 1 ? step * across : wide) * tile)) return false;
                    }
                } else if (!flush_encodes(cb, slot.pool, made, m->second, true, all ? 0 : from, all ? ~0ull : from + bytes)) return false;
            }
            for (const auto &l : d.lays)
                if (const auto m = memories.find(l.base); m != memories.end() && !flush_encodes(cb, slot.pool, made, m->second, true)) return false;
        }
        memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
        // The copies' bytes over the captured ones first, where a texture runs past them or over
        // several (one after another where they may overlap: the newest last).
        bool laid = false;
        for (auto &d : list) {
            if (d.crop_from || !d.seed.handle) continue;
            for (size_t k = 0; k < d.lays.size(); ++k) {
                const auto &l = d.lays[k];
                const auto m = memories.find(l.base);
                if (m == memories.end() || l.from >= m->second.size) {
                    report_unmodelled("xenos renderer", "a pending texture's GPU copy gone before its decode: RAM's bytes there", l.base);
                    continue;
                }
                const VkBufferCopy region{l.from, l.to, std::min(l.bytes, m->second.size - l.from)};
                if (!region.size) continue;
                if (laid && k) memory_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                vkCmdCopyBuffer(cb, m->second.bytes.handle, d.seed.handle, 1, &region);
                laid = true;
            }
        }
        if (laid) memory_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        VkPipeline bound_untile = VK_NULL_HANDLE;
        bool any_staged = false;
        for (auto &d : list) {
            if (d.crop_from) continue;
            if (const VkPipeline own = d.direct ? untile_direct_pipeline : untile_pipeline; own != bound_untile)
                vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, bound_untile = own);
            any_staged |= !d.direct;
            const auto m = memories.find(d.base);
            if (m == memories.end() || m->second.written != d.written) {
                report_unmodelled("xenos renderer", "a pending texture's GPU copy changed from the one its decode was planned for (decoded from it as it is)", d.base);
                if (m == memories.end()) return false;
            }
            if (encode_census) {
                if (d.seed.handle) {
                    for (const auto &l : d.lays) census_read(l.base + l.from, l.base + l.from + l.bytes, census_reads_decode);
                } else {
                    const u64 bytes = (u64{(d.push.pitch + 31) & ~31u} * ((d.rows + 31) & ~31u) * std::max(d.push.faces, 1u)) << d.push.texel_log2;
                    census_read(d.base + d.push.offset, static_cast<u32>(std::min<u64>(u64{d.base} + d.push.offset + bytes, 0xffffffffu)), census_reads_decode);
                }
            }
            const VkBuffer from = d.seed.handle ? d.seed.handle : m->second.bytes.handle;
            VkDescriptorSet set = VK_NULL_HANDLE;
            if (d.direct) {
                set = direct_set(untile_direct_set_layout, {});
                if (!set) return false;
                const VkDescriptorBufferInfo bytes{from, 0, VK_WHOLE_SIZE};
                const VkDescriptorImageInfo image{VK_NULL_HANDLE, d.img.view, VK_IMAGE_LAYOUT_GENERAL};
                const VkWriteDescriptorSet writes[2] = {
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bytes, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &image, nullptr, nullptr}};
                vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
                image_barrier(cb, d.img.handle, d.again ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                              d.again ? VK_ACCESS_SHADER_READ_BIT : 0, VK_ACCESS_SHADER_WRITE_BIT, d.again ? SAMPLING_STAGES : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
            } else {
                set = compute_set(untile_set_layout, {from, d.texels.handle});
                if (!set) return false;
            }
            d.push.memory_bytes = d.seed.handle ? static_cast<u32>(d.seed.size) : m->second.size;
            const VkPipelineLayout own_layout = d.direct ? untile_direct_layout : untile_layout;
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, own_layout, 0, 1, &set, 0, nullptr);
            for (const VkRect2D &part : d.parts) {
                d.push.origin_x = static_cast<u32>(part.offset.x), d.push.origin_y = static_cast<u32>(part.offset.y);
                vkCmdPushConstants(cb, own_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof d.push, &d.push);
                vkCmdDispatch(cb, (part.extent.width + 7) / 8, (part.extent.height + 7) / 8, 1);
            }
            if (!d.again) {
                vkCmdPushConstants(cb, own_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof d.push, &d.push);
                vkCmdDispatch(cb, (d.push.width + 7) / 8, (d.push.height + 7) / 8, d.push.faces);
            }
            ++recording_makeup[5];
        }
        for (auto &d : list)
            if (!d.crop_from && d.direct)
                image_barrier(cb, d.img.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, SAMPLING_STAGES);
        if (any_staged) memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        // XBOX360_DECODE_DUMP=address,trigger,count (a debugging aid): once the trigger file appears, the next `count`
        // decodes from a GPU copy of the texture at that address (4-byte texels) written as the target dumps' colour
        // files (XBOX360_TARGET_DUMP's folder), numbered from 900000000, each logged with its batch.
        static struct decode_dump_config {
            u32 address{}, count{};
            std::string trigger;
            bool armed{};
        } decode_dump = [] {
            decode_dump_config c;
            if (const char *v = test_env("XBOX360_DECODE_DUMP")) {
                const std::string a(v);
                const size_t one = a.find(','), two = one == std::string::npos ? one : a.find(',', one + 1);
                c.address = static_cast<u32>(std::strtoul(a.c_str(), nullptr, 16));
                if (one != std::string::npos) c.trigger = a.substr(one + 1, two == std::string::npos ? std::string::npos : two - one - 1);
                c.count = two == std::string::npos ? 20 : static_cast<u32>(std::strtoul(a.c_str() + two + 1, nullptr, 10));
            }
            return c;
        }();
        static u32 decode_dumps_made = 0;
        if (decode_dump.address && decode_dumps_made < decode_dump.count) {
            if (!decode_dump.armed && !decode_dump.trigger.empty())
                if (FILE *t = std::fopen(decode_dump.trigger.c_str(), "rb")) std::fclose(t), decode_dump.armed = true;
            for (auto &d : list) {
                if (d.crop_from || !decode_dump.armed || decode_dumps_made >= decode_dump.count) continue;
                if ((decode_dump.address != 1 && d.base + d.push.offset != decode_dump.address) || d.texels.size < VkDeviceSize{4} * d.push.width * d.rows)
                    continue; // (address 1: every texture's)
                in_flight::target_dump t;
                t.draw = 900000000 + decode_dumps_made;
                if (!make_buffer(VkDeviceSize{4} * d.push.width * d.rows, VK_BUFFER_USAGE_TRANSFER_DST_BIT, t.colour)) continue;
                t.colour_width = d.push.width, t.colour_height = d.rows;
                const VkBufferCopy region{0, 0, VkDeviceSize{4} * d.push.width * d.rows};
                vkCmdCopyBuffer(cb, d.texels.handle, t.colour.handle, 1, &region);
                std::fprintf(stderr, "[xenos renderer] decode dump %u: %08x %ux%u kind %u endian %u from the copy at %08x+%x (written %llu), batch %llu\n",
                             t.draw, d.base + d.push.offset, d.push.width, d.rows, d.push.kind, d.push.endian, d.base, d.push.memory_bytes,
                             static_cast<unsigned long long>(d.written), static_cast<unsigned long long>(batch_number));
                ++decode_dumps_made;
                slot.dumps.push_back(std::move(t));
                // And the copy's raw bytes it decoded from (as the dump numbered +500000: 4 bytes a "pixel", as many rows).
                if (const auto mem = memories.find(d.base); mem != memories.end() && !d.seed.handle) {
                    in_flight::target_dump raw;
                    raw.draw = 900500000 + decode_dumps_made - 1;
                    const VkDeviceSize take = std::min<VkDeviceSize>(VkDeviceSize{4} * d.push.width * d.rows, mem->second.size - d.push.offset);
                    if (take >= 4 * VkDeviceSize{d.push.width} && make_buffer(take, VK_BUFFER_USAGE_TRANSFER_DST_BIT, raw.colour)) {
                        raw.colour_width = d.push.width, raw.colour_height = static_cast<u32>(take / (4 * VkDeviceSize{d.push.width}));
                        const VkBufferCopy from_copy{d.push.offset, 0, VkDeviceSize{4} * raw.colour_width * raw.colour_height};
                        vkCmdCopyBuffer(cb, mem->second.bytes.handle, raw.colour.handle, 1, &from_copy);
                        slot.dumps.push_back(std::move(raw));
                    }
                }
            }
        }
        for (auto &d : list) {
            if (d.crop_from || d.direct) continue;
            image_barrier(cb, d.img.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {d.push.width, d.rows, 1};
            vkCmdCopyBufferToImage(cb, d.texels.handle, d.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            image_barrier(cb, d.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          SAMPLING_STAGES);
        }
        return true;
    };
    // A vertex shader's memory exports (kind::memory_export): its compute pipeline (the program in
    // xenos_export.comp), the vertex streams and constants as a draw has them, the vertices' indices,
    // and a copy of the destination from the captured bytes, put into RAM when the batch retires.
    std::string export_error;
    // What a stream (slot) or an export's destination (-1) holds of earlier exports still to land, laid over its bytes in `to`,
    // whose first word of slot s is at word placed_at(s). Outside any pass.
    const auto lay_exports = [&](const X::render_command &c, bool destination, VkBuffer to, const auto &placed_at) {
        bool any = false;
        for (const auto &r : c.rare().export_reads) {
            if ((r.slot < 0) != destination) continue;
            const auto o = std::find_if(export_outputs.begin(), export_outputs.end(), [&](const export_output &e) { return e.serial == r.serial; });
            if (o == export_outputs.end() || r.address < o->begin || u64{r.address} + r.bytes > u64{o->begin} + o->bytes) {
                ++export_copies_lacking;
                report_unmodelled("xenos renderer", "a memory export's result named by a later draw, which the renderer lacks: RAM's older bytes");
                continue;
            }
            if (!any)
                memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
            any = true;
            ++export_copies;
            const VkBufferCopy region{r.address - o->begin, VkDeviceSize{4} * placed_at(r.slot) + r.to, r.bytes & ~3u};
            vkCmdCopyBuffer(cb, o->data.handle, to, 1, &region);
            // Two over one range: the later one's last.
            memory_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, SAMPLING_STAGES | VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        }
    };
    // A memory export's destination that stays on the GPU (render_command::keep): in the copy it carries on, or one new over the
    // union of those it overlaps or touches, as encode_resolve places a resolve's; its old bytes there for what it does not write.
    const auto place_export = [&](const X::render_command &c, const std::vector<u8> &captured, buffer &dest, u32 &base) -> bool {
        const u32 begin = c.export_begin, bytes = c.export_bytes;
        std::vector<std::pair<u32, gpu_memory>> joined;
        const auto [lo, hi] = place_resolve(memories, begin, bytes, true, joined);
        base = static_cast<u32>(lo);
        const u32 size = static_cast<u32>(hi - lo);
        gpu_memory m{.size = size, .written = ++memory_writes, .serial = c.serial, .recorded = c.recorded_tick, .kept = true};
        for (const auto &[b, old] : joined) {
            m.serial = std::max(m.serial, old.serial);
            if (old.recorded && (!m.recorded || old.recorded < m.recorded)) m.recorded = old.recorded;
        }
        const auto put_back = [&] {
            for (auto &[b, old] : joined) memories[b] = std::move(old);
            return false;
        };
        if (joined.size() == 1 && joined[0].first == base && joined[0].second.size == size) {
            m.bytes = joined[0].second.bytes;
            m.pending = std::move(joined[0].second.pending);
            // Its put-off encodes that write there first (the rest stay put off).
            if (!flush_encodes(cb, slot.pool, made, m, false, begin, u64{begin} + bytes)) return false;
            memory_barrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        } else {
            if (!make_buffer(std::max<VkDeviceSize>(size, 4), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, m.bytes)) return put_back();
            if (captured.size() == bytes) std::memcpy(static_cast<u8 *>(m.bytes.mapped) + (begin - base), captured.data(), bytes);
            else if (memory && memory->ram && u64{begin} + bytes <= memory->ram_size) std::memcpy(static_cast<u8 *>(m.bytes.mapped) + (begin - base), memory->ram + begin, bytes);
            vmaFlushAllocation(vk->allocator, m.bytes.allocation, 0, VK_WHOLE_SIZE);
            for (auto &[b, old] : joined)
                if (!flush_encodes(cb, slot.pool, made, old, false)) return false;
            memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
            for (size_t k = 0; k < joined.size(); ++k) {
                auto &[b, old] = joined[k];
                if (k) memory_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                const VkBufferCopy region{0, b - base, old.size};
                vkCmdCopyBuffer(cb, old.bytes.handle, m.bytes.handle, 1, &region);
                made.buffers.push_back(old.bytes);
            }
            memory_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        }
        m.writer = submissions + 1; // the batch being recorded
        lay_taken(c, m, base, size);
        note_copy(c.serial, m, joined, base, size, begin, bytes);
        dest = m.bytes;
        memories[base] = std::move(m);
        return true;
    };
    const auto run_export = [&](const X::render_command &c, const bound_textures &sampled) -> bool {
        const VkPipeline pipeline_of = export_pipeline(*c.vs, export_error);
        if (!pipeline_of || c.export_memory < 0 || c.rare().export_indices.empty()) return false;
        std::array<u32, 96> vertex_base{};
        std::vector<i32> placed(c.memory.size(), -1);
        u32 words = 0;
        for (u32 slot_index = 0; slot_index < 96; ++slot_index) {
            const i32 m = c.vertices[slot_index];
            if (m < 0) continue;
            if (placed[static_cast<size_t>(m)] < 0) {
                placed[static_cast<size_t>(m)] = static_cast<i32>(words);
                words += static_cast<u32>(c.memory[static_cast<size_t>(m)].bytes.size() / 4);
            }
            vertex_base[slot_index] = static_cast<u32>(placed[static_cast<size_t>(m)]) - c.vertex_skip[slot_index];
        }
        buffer vertices = dummy_vertices, constants, indices, dest;
        // Streams the GPU holds the newest of (export_streams): from the copies of kept resolves that hold them, their
        // put-off encodes first. One copy holding every stream: bound as it is; else each copied beside the rest.
        struct held_stream {
            u32 slot_index, offset, bytes, placed;
            VkBuffer from;
        };
        std::vector<held_stream> held;
        for (const auto &[slot_index, address] : c.rare().export_streams) {
            const u32 bytes = c.vertex_bytes[slot_index];
            gpu_memory *home = nullptr;
            u32 base = 0;
            for (auto &[b, m] : memories)
                if (b <= address && u64{address} + bytes <= u64{b} + m.size && (!home || m.written > home->written)) home = &m, base = b;
            if (!home) {
                export_error = "xenos renderer: a memory export's stream in a copy of kept resolves the renderer does not hold";
                return false;
            }
            if (!flush_encodes(cb, slot.pool, made, *home, true)) return false;
            held.push_back({slot_index, address - base, bytes, words, home->bytes.handle});
            words += bytes / 4;
        }
        const bool bound_whole = !held.empty() && held[0].placed == 0 && std::all_of(held.begin(), held.end(), [&](const held_stream &h) { return h.from == held[0].from; });
        for (const auto &h : held) vertex_base[h.slot_index] = (bound_whole ? h.offset / 4 : h.placed) - c.vertex_skip[h.slot_index];
        if (!held.empty())
            memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
        if (bound_whole) vertices.handle = held[0].from;
        else if (words) {
            if (!make_buffer(VkDeviceSize{words} * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, vertices)) return false;
            made.buffers.push_back(vertices);
            for (const auto &h : held) {
                const VkBufferCopy region{h.offset, VkDeviceSize{4} * h.placed, h.bytes};
                vkCmdCopyBuffer(cb, h.from, vertices.handle, 1, &region);
            }
            if (!held.empty())
                memory_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
            for (size_t m = 0; m < placed.size(); ++m)
                if (placed[m] >= 0)
                    std::memcpy(static_cast<u8 *>(vertices.mapped) + 4 * static_cast<size_t>(placed[m]), c.memory[m].bytes.data(),
                                c.memory[m].bytes.size() & ~size_t{3});
            vmaFlushAllocation(vk->allocator, vertices.allocation, 0, VK_WHOLE_SIZE);
            lay_exports(c, false, vertices.handle, [&](i32 s) { return static_cast<u32>(placed[static_cast<size_t>(c.vertices[static_cast<size_t>(s)])]); });
        }
        if (!make_buffer(CONSTANT_BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, constants)) return false;
        made.buffers.push_back(constants);
        auto *k = static_cast<u8 *>(constants.mapped);
        std::memset(k, 0, CONSTANT_BYTES);
        c.put_constants(k);
        std::memcpy(k + FETCH_AT, c.fetch.data(), 192 * 4);
        fetch_fast_of(c.fetch.data(), k + FETCH_FAST_AT, (c.vs ? c.vs->fetch_slots : 0) | (c.ps ? c.ps->fetch_slots : 0), ~0u); // (its skeleton moves them on every GPU)
        std::memcpy(k + VERTEX_BASE_AT, vertex_base.data(), 96 * 4);
        std::memcpy(k + TEXTURE_BINDING_AT, sampled.binding.data(), 32 * 4);
        const u32 met[2] = {static_cast<u32>(c.vs_met), 0}, met_hi[2] = {static_cast<u32>(c.vs_met >> 32), 0};
        std::memcpy(k + GUARDS_AT, met, sizeof met);
        std::memcpy(k + GUARDS_HI_AT, met_hi, sizeof met_hi);
        std::memcpy(k + LOOPS_AT, c.loops.data(), sizeof c.loops);
        vmaFlushAllocation(vk->allocator, constants.allocation, 0, VK_WHOLE_SIZE);
        if (!make_buffer(VkDeviceSize{c.rare().export_indices.size()} * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, indices)) return false;
        made.buffers.push_back(indices);
        std::memcpy(indices.mapped, c.rare().export_indices.data(), c.rare().export_indices.size() * 4);
        vmaFlushAllocation(vk->allocator, indices.allocation, 0, VK_WHOLE_SIZE);
        const auto &captured = c.memory[static_cast<size_t>(c.export_memory)].bytes;
        VkDeviceSize dest_at = 0;
        if (c.keep) {
            u32 base = 0;
            if (!place_export(c, captured, dest, base)) return false;
            dest_at = c.export_begin - base;
        }
        // The destination's copy: the readback's, freed when the batch retires.
        else if (!make_buffer((VkDeviceSize{c.export_bytes} + 3) & ~VkDeviceSize{3},
                         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, dest))
            return false;
        if (!c.keep) {
            std::memcpy(dest.mapped, captured.data(), std::min<size_t>(captured.size(), c.export_bytes));
            vmaFlushAllocation(vk->allocator, dest.allocation, 0, VK_WHOLE_SIZE);
            readback rb;
            rb.data = dest;
            rb.address = c.export_begin;
            rb.extent = c.export_bytes;
            rb.serial = c.serial;
            rb.exported = true;
            rb.export_verify = c.export_verify;
            if (c.export_verify) rb.export_expected = c.rare().export_expected;
            else rb.export_base.assign(captured.begin(), captured.begin() + std::min<size_t>(captured.size(), c.export_bytes));
            rb.export_vs = c.vs->hash;
            for (const auto &r : c.rare().export_reads)
                if (r.slot < 0)
                    for (const auto &o : export_outputs)
                        if (o.serial == r.serial && r.address >= o.begin) rb.export_starts.push_back({static_cast<const u8 *>(o.data.mapped) + (r.address - o.begin), r.to, r.bytes});
            slot.readbacks.push_back(std::move(rb));
        }
        // Kept resolves there let go by the command processor (export_over): their bytes from their copies over the captured
        // ones, and the copies with nothing outside the destination freed with this batch.
        if (!c.rare().export_over.empty()) {
            const u64 dest_end = u64{c.export_begin} + c.export_bytes;
            for (const auto &[lo, hi] : c.rare().export_over)
                for (auto &[b, m] : memories) {
                    const u64 from = std::max<u64>(lo, b), to = std::min<u64>(hi, u64{b} + m.size);
                    if (from >= to) continue;
                    // (Of one cut off, those that write what is taken over: the rest stay put off.)
                    if (export_cuts(c, b, m.size) ? !flush_encodes(cb, slot.pool, made, m, true, c.export_begin, dest_end) : !flush_encodes(cb, slot.pool, made, m, true)) return false;
                    memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
                    const VkBufferCopy region{from - b, from - c.export_begin, to - from};
                    vkCmdCopyBuffer(cb, m.bytes.handle, dest.handle, 1, &region);
                }
            memory_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
            const std::lock_guard held_lock(kept_lock);
            for (auto it = memories.begin(); it != memories.end();) {
                const bool within = it->second.kept && it->first >= c.export_begin && u64{it->first} + it->second.size <= dest_end &&
                                    std::none_of(held.begin(), held.end(), [&](const held_stream &h) { return h.from == it->second.bytes.handle; });
                if (!within) {
                    if (export_cuts(c, it->first, it->second.size)) {
                        it->second.size = c.export_begin - it->first;
                        if (const auto k = kept_copies.find(it->first); k != kept_copies.end())
                            k->second.size = it->second.size, k->second.pages.resize(((c.export_begin - 1) >> 12) - (it->first >> 12) + 1);
                    } else if (const auto k = kept_copies.find(it->first); k != kept_copies.end()) {
                        // One that goes on past the destination, or whose stream a draw is held for: the pages taken over are not
                        // its any more (as those the CPU took back).
                        for (const auto &[lo, hi] : c.rare().export_over)
                            for (u64 page = std::max<u64>(lo, it->first) >> 12; page << 12 < std::min<u64>(hi, u64{it->first} + it->second.size); ++page)
                                k->second.pages[page - (it->first >> 12)].taken = true;
                    }
                    ++it;
                    continue;
                }
                made.buffers.push_back(it->second.bytes);
                kept_copies.erase(it->first);
                it = memories.erase(it);
            }
        }
        lay_exports(c, true, dest.handle, [](i32) { return 0u; });
        const VkDescriptorSet set = compute_set(export_set_layout, {vertices.handle, constants.handle, indices.handle, dest.handle}, dest_at, c.keep ? c.export_bytes : VK_WHOLE_SIZE);
        if (!set) return false;
        VkDescriptorSet sets[2]{set, VK_NULL_HANDLE};
        {
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            dai.descriptorPool = slot.pool;
            dai.descriptorSetCount = 1;
            dai.pSetLayouts = &export_texture_set_layout;
            if (vkAllocateDescriptorSets(device, &dai, &sets[1]) != VK_SUCCESS) return false;
            w.dstSet = sets[1];
            w.descriptorCount = texture_bindings;
            w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w.pImageInfo = sampled.images.data();
            vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
        }
        const export_push push{static_cast<u32>(c.rare().export_indices.size()), c.export_begin, c.export_bytes, 0};
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_of);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, export_layout, 0, 2, sets, 0, nullptr);
        vkCmdPushConstants(cb, export_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
        vkCmdDispatch(cb, (push.count + 63) / 64, 1, 1);
        if (c.keep) {
            memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
            return true;
        }
        host_reads = true;
        if (!c.export_verify) export_outputs.push_back({c.serial, c.export_begin, c.export_bytes, dest});
        return true;
    };
    // The draws that read exports' results: each one's streams gathered and the results laid over them right after the last
    // such export of this batch (else before its first command), where no pass is open, so none is broken for it.
    struct gathered {
        buffer vertices;
        std::array<u32, 96> base{};
    };
    std::unordered_map<size_t, gathered> gathered_draws;
    // A draw whose constants an export wrote (constant_reads): its block among others' in one buffer, the results laid into all
    // of them at once there too; the rest of it written as the draw is recorded.
    struct laid_block {
        buffer blocks;
        VkDeviceSize at{};
    };
    std::unordered_map<size_t, laid_block> laid_blocks;
    std::vector<std::vector<size_t>> gather_after; // by command + 1; 0: before the first
    if (reads_exports) {
        std::vector<std::pair<u64, size_t>> exports; // this batch's, by serial
        for (size_t n = 0; n < commands.size(); ++n) {
            if (!commands.note(n).reads_exports) continue;
            const auto &c = commands[n];
            if (c.what == X::render_command::kind::memory_export) exports.emplace_back(c.serial, n);
            if (c.what != X::render_command::kind::draw || (c.rare().export_reads.empty() && c.rare().constant_reads.empty())) continue;
            if (gather_after.empty()) gather_after.resize(commands.size() + 1);
            size_t after = 0;
            for (const auto &[serial, m] : exports)
                if (std::ranges::any_of(c.rare().export_reads, [&](const auto &r) { return r.serial == serial; }) ||
                    std::ranges::any_of(c.rare().constant_reads, [&](const auto &r) { return r.serial == serial; }))
                    after = std::max(after, m + 1);
            gather_after[after].push_back(n);
        }
    }
    const auto lay_constants = [&](const std::vector<size_t> &draws) -> bool {
        constexpr VkDeviceSize STRIDE = BLOCK_STRIDE;
        struct entry {
            u64 serial;
            u32 from, to, words;
        };
        std::vector<entry> entries;
        u32 blocks = 0;
        for (const size_t n : draws) {
            const auto &reads = std::as_const(commands)[n].rare().constant_reads;
            if (reads.empty()) continue;
            for (const auto &r : reads) entries.push_back({r.serial, r.address, static_cast<u32>(STRIDE / 4) * blocks + r.to, r.words});
            laid_blocks[n].at = STRIDE * blocks++;
        }
        if (entries.empty()) return true;
        buffer all, plan;
        if (!make_buffer(STRIDE * std::bit_ceil(blocks), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, all)) return false;
        made.buffers.push_back(all);
        if (!make_buffer(VkDeviceSize{16} * std::bit_ceil(entries.size()), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, plan)) return false;
        made.buffers.push_back(plan);
        for (const size_t n : draws)
            if (const auto b = laid_blocks.find(n); b != laid_blocks.end()) b->second.blocks = all;
        std::ranges::stable_sort(entries, {}, &entry::serial);
        auto *to = static_cast<u32 *>(plan.mapped);
        memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, lay_pipeline);
        for (size_t first = 0; first < entries.size();) {
            size_t last = first;
            while (last < entries.size() && entries[last].serial == entries[first].serial) ++last;
            const auto o = std::find_if(export_outputs.begin(), export_outputs.end(), [&](const export_output &e) { return e.serial == entries[first].serial; });
            if (o == export_outputs.end()) {
                ++export_copies_lacking;
                report_unmodelled("xenos renderer", "a memory export's result named by a later draw, which the renderer lacks: RAM's older bytes");
                first = last;
                continue;
            }
            for (size_t k = first; k < last; ++k) {
                const u32 words[4] = {(entries[k].from - o->begin) / 4, entries[k].to, entries[k].words, 0};
                std::memcpy(to + 4 * k, words, sizeof words);
            }
            const VkDescriptorSet set = compute_set(lay_set_layout, {plan.handle, o->data.handle, all.handle});
            if (!set) return false;
            const lay_push push{static_cast<u32>(first), static_cast<u32>(last - first), 2};
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, lay_layout, 0, 1, &set, 0, nullptr);
            vkCmdPushConstants(cb, lay_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
            vkCmdDispatch(cb, (push.count + 63) / 64, 1, 1);
            first = last;
        }
        vmaFlushAllocation(vk->allocator, plan.allocation, 0, VK_WHOLE_SIZE);
        memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, SAMPLING_STAGES, VK_ACCESS_SHADER_READ_BIT);
        export_constants += blocks;
        return true;
    };
    const auto gather_draws = [&](size_t after) -> bool {
        if (gather_after.empty()) return true;
        if (!lay_constants(gather_after[after])) return false;
        for (const size_t n : gather_after[after]) {
            const auto &c = commands[n];
            if (c.rare().export_reads.empty()) continue;
            gathered g;
            std::vector<u32> placed(c.memory.size(), ~0u);
            u32 words = 0;
            for (u32 s = 0; s < 96; ++s)
                if (const i32 m = c.vertices[s]; m >= 0) {
                    if (placed[static_cast<size_t>(m)] == ~0u) placed[static_cast<size_t>(m)] = words, words += static_cast<u32>(c.memory[static_cast<size_t>(m)].bytes.size() / 4);
                    g.base[s] = placed[static_cast<size_t>(m)] - c.vertex_skip[s];
                }
            if (!words) continue;
            if (!make_buffer(VkDeviceSize{words} * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, g.vertices)) return false;
            made.buffers.push_back(g.vertices);
            for (size_t m = 0; m < placed.size(); ++m)
                if (placed[m] != ~0u) std::memcpy(static_cast<u8 *>(g.vertices.mapped) + 4 * size_t{placed[m]}, c.memory[m].bytes.data(), c.memory[m].bytes.size() & ~size_t{3});
            vmaFlushAllocation(vk->allocator, g.vertices.allocation, 0, VK_WHOLE_SIZE);
            lay_exports(c, false, g.vertices.handle, [&](i32 s) { return placed[static_cast<size_t>(c.vertices[static_cast<size_t>(s)])]; });
            gathered_draws.emplace(n, g);
        }
        return true;
    };
    if (!gather_draws(0)) return fail("xenos renderer: a draw's vertex buffer over a memory export's result");
    // A draw's indices from memory as the host draws them: swapped as VGT_DMA_SIZE says, 24 bits used (VGT_INDX_OFFSET is
    // added in xenos.vert); the reset index (VGT_MULTI_PRIM_IB_RESET_INDX, compared as stored) restarts the strip where
    // enabled: Vulkan's all-ones index.
    const auto converted_indices = [](const X::render_command &c, u32 *out) {
        const auto &bytes = c.memory[static_cast<size_t>(c.indices)].bytes;
        const u32 count = c.initiator >> 16;
        const bool restart = ((c.reg(CTX::PA_SU_SC_MODE_CNTL) >> 21) & 1) != 0;
        const u32 reset = c.reg(CTX::VGT_MULTI_PRIM_IB_RESET_INDX) & 0xffffff;
        const u32 reset_as = restart ? reset : 0xffffffffu;
        switch (c.index_endian & 3) {
            case 1: convert_indices<1>(bytes.data(), bytes.size(), c.index_32, count, reset_as, out); break;
            case 2: convert_indices<2>(bytes.data(), bytes.size(), c.index_32, count, reset_as, out); break;
            case 3: convert_indices<3>(bytes.data(), bytes.size(), c.index_32, count, reset_as, out); break;
            default: convert_indices<0>(bytes.data(), bytes.size(), c.index_32, count, reset_as, out); break;
        }
    };
    // The kept buffers the command processor dropped with a command, once that command is recorded
    // (a later one naming the key again brought its bytes): freed when the batch retires.
    const auto drop_kept = [&](const X::render_command &c) {
        for (u64 key : c.rare().drop_buffers)
            if (const auto *k = kept_buffers.find(key)) {
                for (const auto &o : k->also) made.slices.emplace_back(o.arena, o.slice);
                if (k->arena >= 0) made.slices.emplace_back(static_cast<u32>(k->arena), k->slice);
                else made.buffers.push_back(k->b);
                kept_buffers.erase(key);
            } else if (const auto *index = kept_index_buffers.find(key)) {
                made.buffers.push_back(index->b);
                kept_index_buffers.erase(key);
            }
    };
    struct drops_after {
        const decltype(drop_kept) &drop;
        const X::command_list &commands;
        size_t n{};
        ~drops_after() {
            if (n) drop(commands[n - 1]);
        }
    } last_drops{drop_kept, commands};
    beside.wait();
    batch_builds = pack_builds();
    if (fast_linking) link_commands += commands.size(), say_links();
    if (pack) {
        const auto looked_from = std::chrono::steady_clock::now();
        const u64 asked = ahead_queued;
        for (size_t n = commands.size(); n-- > 0;)
            if (!ahead[n] && commands.note(n).draws()) ahead[n] = pack_ahead(commands[n]);
        if (ahead_queued != asked) look_further();
        job_now.ahead_ns += ns_since(looked_from);
        // (Not with the player's choice that nothing waits for a pipeline: leave_out_unready.)
        if (quick_asked && !leave_out_unready) pack_settle();
        quick_asked = false;
    }
    const auto tr2 = job_times::clock::now();
    for (size_t n = 0; n < commands.size(); ++n) {
        commands.look_ahead(n);
        if (n + 2 < commands.size()) {
            const auto &soon = commands[n + 2];
            for (u32 w = 0; w < 3; ++w)
                if (soon.vertex_slots[w]) kept_buffers.ahead(soon.vertex_keys[32 * w + static_cast<u32>(std::countr_zero(soon.vertex_slots[w]))]);
            kept_index_buffers.ahead(soon.index_key);
        }
        if (n && commands.note(n - 1).drops) drop_kept(commands[n - 1]);
        last_drops.n = n + 1;
        struct stamp_after {
            VkCommandBuffer cb;
            VkQueryPool queries;
            u32 index;
            ~stamp_after() {
                if (queries && !times.whole) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, index);
            }
        } stamp{cb, queries, static_cast<u32>(n) + 2};
        const auto &c = commands[n];
        const auto &note = commands.note(n);
        // Kept copies nothing needs any more (drop_kept): gone with this batch, its earlier draws and those in flight still theirs.
        if (note.drops && !c.rare().drop_kept.empty()) {
            const std::lock_guard held_lock(kept_lock);
            for (const auto &[from, to] : c.rare().drop_kept)
                for (auto it = memories.begin(); it != memories.end();) {
                    if (!it->second.kept || it->first < from || u64{it->first} + it->second.size > to) {
                        ++it;
                        continue;
                    }
                    drop_encodes(made, it->second);
                    made.buffers.push_back(it->second.bytes);
                    kept_copies.erase(it->first);
                    it = memories.erase(it);
                    ++kept_dropped;
                }
        }
        writes_before(n);
        // The textures whose copies the resolve before made final (or the batch's start), outside
        // any pass (none is open after a resolve).
        if (!decodes[n].empty()) {
            if (current) {
                vkCmdEndRenderPass(cb);
                current = VK_NULL_HANDLE;
                phase(PHASE_OTHER);
                ++times.pass_ends[1];
            }
            phase(PHASE_DECODE);
            if (!decode_textures(decodes[n])) return fail("xenos renderer: a pending texture's decode");
            phase(PHASE_OTHER);
        }
        if (note.what == X::render_command::kind::memory_export) {
            if (current) {
                vkCmdEndRenderPass(cb);
                current = VK_NULL_HANDLE;
                phase(PHASE_OTHER);
                ++times.pass_ends[0];
            }
            if (!run_export(c, textures[n])) return fail(export_error.empty() ? "xenos renderer: a memory export" : export_error.c_str());
            if (!gather_draws(n + 1)) return fail("xenos renderer: a draw's vertex buffer over a memory export's result");
            continue;
        }
        colors ts{};
        target *zt = nullptr;
        if (!targets_of(commands.note(n), ts, zt)) return fail("xenos renderer: a render target");
        // A resolve's source (none for a depth resolve: its depth target); a draw's target 0.
        target *t = c.depth_resolve() ? nullptr : ts[c.what == X::render_command::kind::resolve ? c.resolve_source() : 0];
        if (note.what == X::render_command::kind::resolve) {
            if (current) {
                vkCmdEndRenderPass(cb);
                current = VK_NULL_HANDLE;
                phase(PHASE_OTHER);
                ++times.pass_ends[0];
            }
            // A resolve through a view: the one other colour target that wrote all the rectangle's tiles last and holds them at
            // the same places as the surface resolved (the same base and tiles a row, neither 64-bit: a 640x360 4x surface over a
            // 1280x720 one's EDRAM, or the same samples as another format's words). The resolve only reads, so the tiles stay that
            // target's: taken by the surface, the next draw into the owner copied the whole of them back.
            // `through`: a resolve kept on the GPU reads the owner itself (xenos_resolve.comp), nothing carried into the surface
            // first. Not where the surface's picture is kept (made from the surface's image); samples of another format averaged
            // are left to the copy (the average's rounding rests on the values held).
            // XBOX360_RESOLVE_VIEWS=0: none (resolve_views); XBOX360_RESOLVE_THROUGH=0: every one carried into its surface.
            target *through = nullptr, *view_of = nullptr;
            bool view_picture = false;
            u32 view_code = 0;
            bool view_rounds = false;
            // The owner's image holds more than EDRAM's words (7e3 as half floats, 8:8:8:8 gamma as 16 bits linear): the trip into the
            // surface and back, which leaves it EDRAM's words, is owed (edram_owed). XBOX360_VIEWS_UNROUNDED=1, a test: not made at
            // all, and the owner keeps what its image holds.
            static const bool unrounded = test_env("XBOX360_VIEWS_UNROUNDED") != nullptr;
            static const bool through_on = !(test_env("XBOX360_RESOLVE_THROUGH") && test_env("XBOX360_RESOLVE_THROUGH")[0] == '0');
            static const bool through_unkept = test_env("XBOX360_DIRECT_RESOLVES") && test_env("XBOX360_DIRECT_RESOLVES")[0] == '3';
            view_tiles.clear();
            if (resolve_views && t && c.copy && !c.clear_color && !wide_target(false, t->format) && c.rect_w && c.rect_h && c.rect_x + c.rect_w <= t->width &&
                c.rect_y + c.rect_h <= t->height) {
                const u32 tw = tile_width(t->msaa, false), th = tile_height(t->msaa), per_row = (t->pitch + tw - 1) / tw;
                u64 owner = 0;
                bool one = per_row && (c.rect_x + c.rect_w + tw - 1) / tw <= per_row;
                for (u32 ty = c.rect_y / th; one && ty * th < c.rect_y + c.rect_h; ++ty)
                    for (u32 tx = c.rect_x / tw; tx * tw < c.rect_x + c.rect_w; ++tx) {
                        const u32 k = (t->base + ty * per_row + tx) % EDRAM_TILES;
                        const u64 from = edram_owner[k];
                        if (!from || from == FILLED || from == t->key || (owner && from != owner)) {
                            one = false;
                            break;
                        }
                        owner = from;
                        view_tiles.push_back(k);
                    }
                if (const auto found = one ? targets.find(owner) : targets.end(); found != targets.end()) {
                    target &u = found->second;
                    const u32 utw = tile_width(u.msaa, false);
                    const u32 sx = t->msaa == 2 ? 2 : 1, sy = t->msaa ? 2 : 1, usx = u.msaa == 2 ? 2 : 1, usy = u.msaa ? 2 : 1;
                    if (!u.depth && !wide_target(false, u.format) && u.base % EDRAM_TILES == t->base % EDRAM_TILES && (u.pitch + utw - 1) / utw == per_row &&
                        (c.rect_x + c.rect_w) * sx <= u.width * usx && (c.rect_y + c.rect_h) * sy <= u.height * usy)
                        view_of = &u;
                }
                // How the view reads its owner's words (colour_recode). One of its owner's own kind of word over tiles owed a trip
                // (edram_owed): of 7e3 as half floats, all of them owed one, the resolve's shader rounds each sample to its word
                // itself (view_rounds), and the tiles stay owed. Else it is no view: the trip is made, and the surface has the tile
                // from it. XBOX360_VIEW_ROUNDS=0: always.
                if (view_of) {
                    view_code = colour_recode(*view_of, *t);
                    if (!view_code && edram_owed_tiles && std::any_of(view_tiles.begin(), view_tiles.end(), [&](u32 k) { return edram_owed[k] != 0; })) {
                        static const bool rounds_on = !(test_env("XBOX360_VIEW_ROUNDS") && test_env("XBOX360_VIEW_ROUNDS")[0] == '0');
                        view_rounds = rounds_on && word_kind(*view_of) == 2 && word_kind(*t) == 2 &&
                                      std::all_of(view_tiles.begin(), view_tiles.end(), [&](u32 k) { return edram_owed[k] != 0; });
                        if (view_rounds) view_code = 2u | 2u << 4;
                        else view_of = nullptr, ++owed_not_viewed;
                    }
                }
                // One with a picture: where the owner's pixels are its own as they are (the same format, one sample each), which
                // go into the picture from the owner. XBOX360_PICTURE_THROUGH=0: none, the view brought up to date first.
                static const bool picture_through = !(test_env("XBOX360_PICTURE_THROUGH") && test_env("XBOX360_PICTURE_THROUGH")[0] == '0');
                const bool own_picture = c.keep_picture && resolve_pictures[n].img;
                if (view_of && through_on && direct_resolves && c.gpu_memory && (c.keep || (through_unkept && encoded_readback)) && !c.traced && !verify_encode &&
                    (!own_picture || (picture_through && view_of->img.format == t->img.format && view_of->samples == VK_SAMPLE_COUNT_1_BIT &&
                                      t->samples == VK_SAMPLE_COUNT_1_BIT && !view_code))) {
                    const VkFormat f = t->img.format;
                    const bool held = f == TARGET_FORMAT || f == PACKED10_FORMAT || f == VK_FORMAT_R16G16B16A16_SFLOAT || f == VK_FORMAT_R32G32B32A32_SFLOAT ||
                                      f == VK_FORMAT_R32_SFLOAT || f == VK_FORMAT_R32G32_SFLOAT;
                    const u32 select = (c.reg(CTX::RB_COPY_CONTROL) >> 4) & 7;
                    const bool multisampled = t->samples != VK_SAMPLE_COUNT_1_BIT;
                    const bool average = multisampled && (select == 6 || (t->samples == VK_SAMPLE_COUNT_2_BIT && select == 4));
                    static const bool no_average = test_env("XBOX360_DIRECT_RESOLVES") && test_env("XBOX360_DIRECT_RESOLVES")[0] == '2';
                    if (held && !(average && no_average) && (view_code ? !average || view_rounds : view_of->img.format == f)) through = view_of;
                }
                // One whose picture a compute pass writes: the picture from the owner, the bytes from the picture (view_pictures).
                // (Samples averaged: four of 8:8:8:8, which the pass averages as the host's resolve does, where that is known
                // (view_averages); the bytes are then the picture's, as an encode put off makes them. One made at once is of
                // the samples, a step of 255 apart in some ties: that resolve is carried into its surface, as are others' averages.)
                if (view_pictures && view_of && own_picture && c.gpu_memory && (c.keep || (through_unkept && encoded_readback)) && !c.traced && !verify_encode &&
                    (t->img.format == TARGET_FORMAT || t->img.format == PACKED10_FORMAT) && resolve_pictures[n].format == t->img.format && word_kind(*view_of) &&
                    word_kind(*t)) {
                    const u32 select = (c.reg(CTX::RB_COPY_CONTROL) >> 4) & 7;
                    const bool average = t->samples != VK_SAMPLE_COUNT_1_BIT && (select == 6 || (t->samples == VK_SAMPLE_COUNT_2_BIT && select == 4));
                    const auto held_now = pictures.find(resolve_pictures[n].at);
                    const bool put_off = held_now != pictures.end() && held_now->second.img.handle == resolve_pictures[n].img && picture_encodes &&
                                         picture_encodes != 2 && lazy_encodes && c.keep && !c.encode_now;
                    if (!average || (t->samples == VK_SAMPLE_COUNT_4_BIT && t->img.format == TARGET_FORMAT && view_averages && (put_off || averaged_from_picture))) {
                        // (Its picture not a storage image yet: this destination's next one is, view_dests.)
                        if (held_now != pictures.end() && held_now->second.img.handle == resolve_pictures[n].img && held_now->second.by_view)
                            through = view_of, view_picture = true;
                        else
                            view_dests.insert(resolve_pictures[n].at);
                    }
                }
                if (view_rounds && !through) view_of = nullptr, view_code = 0, view_rounds = false, ++owed_not_viewed; // (not read by the shader: the trip)
                views_rounded += view_rounds;
            }
            {
                // What it reads and clears, from the targets that last wrote those tiles of EDRAM.
                const i32 rx0 = static_cast<i32>(c.rect_x), ry0 = static_cast<i32>(c.rect_y);
                const i32 rx1 = rx0 + static_cast<i32>(c.rect_w), ry1 = ry0 + static_cast<i32>(c.rect_h);
                // A target only cleared (not read by the copy) needs none of the tiles the clear covers.
                sync_cause = c.copy ? 1 : 2;
                const pixel_rect cleared{rx0, ry0, rx1, ry1};
                // (A view resolved again with its owner not readied since: the surface holds the rectangle already.)
                const bool mirrored = view_of && t->mirror_of == view_of->key && t->mirror_at == view_of->readied && t->mirror_generation == edram_generation &&
                                      rx0 >= t->mirror_x0 && ry0 >= t->mirror_y0 && rx1 <= t->mirror_x1 && ry1 <= t->mirror_y1;
                if (t && (c.copy || c.clear_color) && !through && !mirrored) {
                    edram_sync(cb, *t, rx0, ry0, rx1, ry1, [] {}, c.copy ? pixel_rect{} : cleared);
                    if (view_of) {
                        // Read only: the tiles are their owner's again (the surface holds what they held, till the owner draws on).
                        for (const u32 k : view_tiles) edram_owner[k] = view_of->key;
                        t->synced_at = 0;
                        t->mirror_of = view_of->key, t->mirror_at = view_of->readied, t->mirror_generation = edram_generation;
                        t->mirror_x0 = rx0, t->mirror_y0 = ry0, t->mirror_x1 = rx1, t->mirror_y1 = ry1;
                    }
                }
                // (The surface holds them where they were carried in; read through, or by a picture, it does not.)
                if (view_of && !mirrored && !unrounded && view_code && !view_rounds && finer_than_edram(*view_of))
                    owe_tiles(*t, *view_of, pixel_rect{rx0, ry0, rx1, ry1}, !through);
                if (view_of) ++(view_picture ? views_pictured : through ? views_through : mirrored ? views_mirrored : views_copied);
                sync_cause = c.copy && !t ? 3 : 4;
                if (c.clear_depth || (c.copy && !t)) edram_sync(cb, *zt, rx0, ry0, rx1, ry1, [] {}, c.copy && !t ? pixel_rect{} : cleared);
                if (c.clear_depth && zt->words()) words_cleared(*zt, rx0, ry0, rx1, ry1);
            }
            if (!c.copy) goto clears;
            if (!t) {
                // A depth resolve: the rectangle's depth and stencil read out, made into the guest's
                // words when the batch retires.
                pending_resolve r{n, {}, {}};
                const VkDeviceSize pixels = VkDeviceSize{c.rect_w} * c.rect_h;
                const bool multisampled = zt->samples != VK_SAMPLE_COUNT_1_BIT;
                constexpr VkAccessFlags ds_access = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                constexpr VkPipelineStageFlags ds_stages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
                // Its picture (render_command::keep_picture: made as the batch's draws were bound), written by the
                // conversion itself with the bytes; a storage image's layout around that.
                const VkImage depth_picture = c.keep_picture ? resolve_pictures[n].img : VK_NULL_HANDLE;
                const VkImageView depth_picture_view = depth_picture ? resolve_pictures[n].view : VK_NULL_HANDLE;
                const u32 depth_picture_at = resolve_pictures[n].x | resolve_pictures[n].y << 16;
                const auto picture_open = [&] {
                    if (!depth_picture) return;
                    const bool fresh = resolve_pictures[n].fresh;
                    image_barrier(cb, depth_picture, fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                                  fresh ? 0 : VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT, fresh ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : SAMPLING_STAGES,
                                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                };
                const auto picture_close = [&] {
                    if (!depth_picture) return;
                    image_barrier(cb, depth_picture, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT,
                                  VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, SAMPLING_STAGES);
                };
                // (XBOX360_DIRECT_RESOLVES=3, a test for replays, which keep none on the GPU: one not kept is read from its target too, the
                // bytes the GPU made of it brought back.)
                static const bool depth_unkept_too = test_env("XBOX360_DIRECT_RESOLVES") && test_env("XBOX360_DIRECT_RESOLVES")[0] == '3';
                if (direct_resolves && c.gpu_memory && (c.keep || (depth_unkept_too && encoded_readback)) && !c.traced && !verify_encode &&
                    depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT)
                    if (const VkImageView stencil = stencil_view(*zt)) {
                        // Kept on the GPU: converted from the depth target itself, no copies of it made first.
                        const VkImageLayout readable = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
                        target_barrier(cb, *zt, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, readable, ds_access, VK_ACCESS_SHADER_READ_BIT,
                                      ds_stages, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                        phase(PHASE_ENCODE);
                        picture_open();
                        const u32 select = ((c.reg(CTX::RB_COPY_CONTROL) >> 4) & 7) << 8;
                        // Read as an 8:8:8:8 texture too (by_resolve): its words into that texture's image with the picture, and the bytes put off,
                        // read back from there (stencil and all). Not where they are made at once: the texture is decoded from them then.
                        pending_decode *into = nullptr;
                        if (depth_picture)
                            for (pending_decode &d : decodes[n + 1])
                                if (d.by_resolve) into = &d;
                        const bool put_off = into && picture_encodes && picture_encodes != 2 && lazy_encodes && c.keep && !c.encode_now && !decoded_check;
                        direct_source from{zt->img.view, stencil, readable, multisampled ? 3u : 2u, select};
                        if (put_off)
                            from = {into->img.view, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0u, 0u}, from.put_off = from.decoded = true,
                            from.picture_at = into->at_x | into->at_y << 16;
                        const bool encoded = put_off ? encode_resolve(c, r, true, &from) : encode_resolve(c, r, true, &from, depth_picture_view, depth_picture_at);
                        resolves.push_back(r);
                        if (!encoded) return fail("xenos renderer: a depth resolve's GPU copy");
                        if (into && (put_off || decoded_check)) {
                            phase(PHASE_DECODE);
                            resolve_texture_push push{conversion_of(c, false, true), into->push.kind, into->push.signs, into->push.image_format, into->push.scale,
                                                      into->at_x | into->at_y << 16};
                            push.to.source = select, push.to.picture_at = depth_picture_at;
                            const VkDescriptorSet set = direct_set(depth_texture_set_layout, {});
                            if (!set) return fail("xenos renderer: a depth resolve into a texture");
                            const VkDescriptorImageInfo read[2] = {{vk->sampler_nearest, zt->img.view, readable}, {vk->sampler_nearest, stencil, readable}};
                            const VkDescriptorImageInfo written[2] = {{VK_NULL_HANDLE, into->img.view, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, depth_picture_view, VK_IMAGE_LAYOUT_GENERAL}};
                            VkWriteDescriptorSet writes[4]{};
                            for (u32 i = 0; i < 4; ++i)
                                writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1,
                                             i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, i < 2 ? &read[i] : &written[i - 2], nullptr, nullptr};
                            vkUpdateDescriptorSets(device, 4, writes, 0, nullptr);
                            if (decoded_check) memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
                            image_barrier(cb, into->img.handle, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                                          SAMPLING_STAGES, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, depth_texture_pipelines[multisampled ? 1 : 0]);
                            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, depth_texture_layout, 0, 1, &set, 0, nullptr);
                            vkCmdPushConstants(cb, depth_texture_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
                            vkCmdDispatch(cb, (c.rect_w + 7) / 8, (c.rect_h + 7) / 8, 1);
                            image_barrier(cb, into->img.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, SAMPLING_STAGES);
                            into->done = true;
                            ++textures_by_resolve, textures_by_resolve_put_off += put_off;
                            if (put_off) ++depth_pictures_written;
                            if (direct_source back{}; decoded_check && !check_texture(c, *into, gives_back(*into, back) ? &back : nullptr)) return fail("xenos renderer: a texture's check");
                        }
                        picture_close();
                        target_barrier(cb, *zt, readable, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, ds_access,
                                      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, ds_stages);
                        phase(PHASE_OTHER);
                        goto clears;
                    }
                const VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                                 (c.gpu_memory || multisampled ? VK_BUFFER_USAGE_STORAGE_BUFFER_BIT : 0);
                if (!make_buffer(pixels * 4, usage, r.readback) || !make_buffer((pixels + 3) & ~VkDeviceSize{3}, usage, r.stencil)) {
                    free_buffer(r.readback);
                    return fail("xenos renderer: a depth resolve's readback buffers could not be made");
                }
                phase(PHASE_READBACK);
                if (multisampled) {
                    // One sample of each pixel (the capture's select: xenos_draw.cpp), read by a compute
                    // pass (a multisampled image is not copied to a buffer), as a copy would leave it.
                    const VkImageView stencil = stencil_view(*zt);
                    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                    dai.descriptorPool = recording_pool;
                    dai.descriptorSetCount = 1;
                    dai.pSetLayouts = &depth_sample_set_layout;
                    VkDescriptorSet set{};
                    if (!stencil || vkAllocateDescriptorSets(device, &dai, &set) != VK_SUCCESS) {
                        free_buffer(r.readback);
                        free_buffer(r.stencil);
                        return fail("xenos renderer: a multisampled depth resolve's descriptors");
                    }
                    const VkImageLayout readable = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
                    const VkDescriptorImageInfo images[2] = {{vk->sampler_nearest, zt->img.view, readable}, {vk->sampler_nearest, stencil, readable}};
                    const VkDescriptorBufferInfo buffers[2] = {{r.readback.handle, 0, VK_WHOLE_SIZE}, {r.stencil.handle, 0, VK_WHOLE_SIZE}};
                    VkWriteDescriptorSet writes[4]{};
                    for (u32 i = 0; i < 4; ++i) {
                        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                        writes[i].dstSet = set;
                        writes[i].dstBinding = i;
                        writes[i].descriptorCount = 1;
                        writes[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                        if (i < 2) writes[i].pImageInfo = &images[i];
                        else writes[i].pBufferInfo = &buffers[i - 2];
                    }
                    vkUpdateDescriptorSets(device, 4, writes, 0, nullptr);
                    vkCmdFillBuffer(cb, r.stencil.handle, 0, VK_WHOLE_SIZE, 0);
                    memory_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                   VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
                    target_barrier(cb, *zt, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, readable, ds_access,
                                  VK_ACCESS_SHADER_READ_BIT, ds_stages, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                    const depth_sample_push push{c.rect_x, c.rect_y, c.rect_w, c.rect_h, (c.reg(CTX::RB_COPY_CONTROL) >> 4) & 7,
                                                 depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT ? 1u : 0u};
                    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, depth_sample_pipeline);
                    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, depth_sample_layout, 0, 1, &set, 0, nullptr);
                    vkCmdPushConstants(cb, depth_sample_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
                    vkCmdDispatch(cb, (c.rect_w + 7) / 8, (c.rect_h + 7) / 8, 1);
                    target_barrier(cb, *zt, readable, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
                                  ds_access, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, ds_stages);
                    memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
                    host_reads = true;
                    phase(PHASE_ENCODE);
                    picture_open();
                    const bool encoded = !c.gpu_memory || encode_resolve(c, r, true, nullptr, depth_picture_view, depth_picture_at);
                    resolves.push_back(r);
                    if (!encoded) return fail("xenos renderer: a depth resolve's GPU copy");
                    picture_close();
                    phase(PHASE_OTHER);
                    goto clears;
                }
                target_barrier(cb, *zt, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              ds_access, VK_ACCESS_TRANSFER_READ_BIT, ds_stages, VK_PIPELINE_STAGE_TRANSFER_BIT);
                VkBufferImageCopy copy{};
                copy.imageOffset = {static_cast<i32>(c.rect_x), static_cast<i32>(c.rect_y), 0};
                copy.imageExtent = {c.rect_w, c.rect_h, 1};
                copy.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
                vkCmdCopyImageToBuffer(cb, zt->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r.readback.handle, 1, &copy);
                copy.imageSubresource = {VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1};
                vkCmdCopyImageToBuffer(cb, zt->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r.stencil.handle, 1, &copy);
                target_barrier(cb, *zt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                              VK_ACCESS_TRANSFER_READ_BIT, ds_access, VK_PIPELINE_STAGE_TRANSFER_BIT, ds_stages);
                phase(PHASE_ENCODE);
                picture_open();
                const bool encoded = !c.gpu_memory || encode_resolve(c, r, true, nullptr, depth_picture_view, depth_picture_at);
                resolves.push_back(r);
                if (!encoded) return fail("xenos renderer: a depth resolve's GPU copy");
                picture_close();
                phase(PHASE_OTHER);
                goto clears;
            }
            {
            pending_resolve r{n, {}};
            const VkDeviceSize pixel_bytes = host_bytes(t->img.format);
            r.float32 = t->img.format == VK_FORMAT_R32G32B32A32_SFLOAT;
            r.pair32 = t->img.format == VK_FORMAT_R32G32_SFLOAT;
            // Its picture kept for draws that read the destination before it is in RAM (made as the batch's draws were bound:
            // resolve_pictures), from `from` in TRANSFER_SRC, its samples averaged where it is multisampled.
            const auto to_picture = [&](VkImage from, VkOffset3D from_at, bool average) {
                struct {
                    VkImage handle;
                } pic{resolve_pictures[n].img};
                const bool fresh = resolve_pictures[n].fresh;
                if (const auto k = pictures.find(resolve_pictures[n].at); k != pictures.end() && k->second.img.handle == pic.handle) k->second.filled_owner = 0;
                image_barrier(cb, pic.handle, fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, fresh ? 0 : VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                              fresh ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                                    : SAMPLING_STAGES,
                              VK_PIPELINE_STAGE_TRANSFER_BIT);
                const VkImageSubresourceLayers whole{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                const VkOffset3D to_at{static_cast<i32>(resolve_pictures[n].x + c.rect_x), static_cast<i32>(resolve_pictures[n].y + c.rect_y), 0}; // at its place in the surface
                if (average) {
                    const VkImageResolve region{whole, from_at, whole, to_at, {c.rect_w, c.rect_h, 1}};
                    vkCmdResolveImage(cb, from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, pic.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                } else {
                    const VkImageCopy region{whole, from_at, whole, to_at, {c.rect_w, c.rect_h, 1}};
                    vkCmdCopyImage(cb, from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, pic.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                }
                image_barrier(cb, pic.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              SAMPLING_STAGES);
            };
            const bool pictured = c.keep_picture && resolve_pictures[n].img;
            if (view_picture) {
                // (`through` is the owner: nothing was carried into the surface.)
                const target &owner = *view_of;
                const u32 select = (c.reg(CTX::RB_COPY_CONTROL) >> 4) & 7;
                const bool multisampled = t->samples != VK_SAMPLE_COUNT_1_BIT;
                const bool average = multisampled && (select == 6 || (t->samples == VK_SAMPLE_COUNT_2_BIT && select == 4));
                const u32 ka = word_kind(owner), kb = word_kind(*t);
                const u32 words = t->img.format == TARGET_FORMAT ? 0u : 1u;
                const u32 source = words | (average ? static_cast<u32>(t->samples) << 4 : 0u) | (multisampled && !average ? select << 8 : 0u) | 1u << 24 |
                                   (t->msaa == 2 ? 1u << 12 : 0u) | (t->msaa ? 1u << 13 : 0u) | (owner.msaa == 2 ? 1u << 14 : 0u) | (owner.msaa ? 1u << 15 : 0u) |
                                   (ka == kb ? 0u : (ka | kb << 4) << 16);
                const u32 in_x = resolve_pictures[n].x + c.rect_x, in_y = resolve_pictures[n].y + c.rect_y; // its place in the picture
                const auto pic_now = pictures.find(resolve_pictures[n].at);
                picture *const kept = pic_now != pictures.end() && pic_now->second.img.handle == resolve_pictures[n].img ? &pic_now->second : nullptr;
                const bool same = kept && kept->filled_owner == owner.key && kept->filled_at == owner.readied && kept->filled_surface == t->key && kept->filled_x == in_x &&
                                  kept->filled_y == in_y && kept->filled_w == c.rect_w && kept->filled_h == c.rect_h && kept->filled_source == source;
                // Its bytes from the picture: put off where the picture stays this destination's (one replaced later in this batch
                // goes with the batch).
                const bool at_once = !kept || !picture_encodes || picture_encodes == 2 || !(lazy_encodes && c.keep && !c.encode_now);
                direct_source from{resolve_pictures[n].view, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0u, words};
                from.put_off = !at_once, from.picture_at = resolve_pictures[n].x | resolve_pictures[n].y << 16;
                const auto fill = [&]() -> bool {
                    if (same) {
                        ++view_pictures_same;
                        return true;
                    }
                    const VkDescriptorSet set = direct_set(view_picture_set_layout, {});
                    if (!set) return false;
                    const VkDescriptorImageInfo read{vk->sampler_nearest, owner.img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    const VkDescriptorImageInfo written{VK_NULL_HANDLE, resolve_pictures[n].view, VK_IMAGE_LAYOUT_GENERAL};
                    const VkWriteDescriptorSet writes[2] = {
                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &read, nullptr, nullptr},
                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &written, nullptr, nullptr}};
                    vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
                    phase(PHASE_READBACK);
                    image_barrier(cb, owner.img.handle, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                  VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                    const bool fresh = resolve_pictures[n].fresh;
                    image_barrier(cb, resolve_pictures[n].img, fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                                  fresh ? 0 : VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT, fresh ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : SAMPLING_STAGES,
                                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                    resolve_push push{};
                    push.rect_x = c.rect_x, push.rect_y = c.rect_y, push.rect_w = c.rect_w, push.rect_h = c.rect_h;
                    push.source = source, push.picture_at = from.picture_at;
                    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, view_picture_pipelines[owner.samples != VK_SAMPLE_COUNT_1_BIT ? 1 : 0]);
                    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, view_picture_layout, 0, 1, &set, 0, nullptr);
                    vkCmdPushConstants(cb, view_picture_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
                    vkCmdDispatch(cb, (c.rect_w + 7) / 8, (c.rect_h + 7) / 8, 1);
                    image_barrier(cb, resolve_pictures[n].img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT,
                                  VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, SAMPLING_STAGES);
                    image_barrier(cb, owner.img.handle, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
                                  VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                  VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
                    ++view_pictures_made;
                    if (kept) {
                        kept->filled_owner = owner.key, kept->filled_at = owner.readied, kept->filled_surface = t->key;
                        kept->filled_x = in_x, kept->filled_y = in_y, kept->filled_w = c.rect_w, kept->filled_h = c.rect_h, kept->filled_source = source;
                    }
                    return true;
                };
                // (At once: those that read the picture's old pixels first. Put off: encode_resolve runs or drops them.)
                if (at_once && (!flush_picture_readers(cb, slot.pool, made, from.view, in_x, in_y, c.rect_w, c.rect_h) || !fill())) return fail("xenos renderer: a view's picture");
                phase(PHASE_ENCODE);
                const bool encoded = encode_resolve(c, r, false, &from);
                resolves.push_back(r);
                if (!encoded) return fail("xenos renderer: a resolve's GPU copy");
                if (!at_once && !fill()) return fail("xenos renderer: a view's picture");
                phase(PHASE_OTHER);
                goto clears;
            }
            // (XBOX360_DIRECT_RESOLVES=3, a test for replays, which keep none on the GPU: one not kept is read from its target too, the
            // bytes the GPU made of it brought back.)
            static const bool unkept_too = test_env("XBOX360_DIRECT_RESOLVES") && test_env("XBOX360_DIRECT_RESOLVES")[0] == '3';
            if (direct_resolves && c.gpu_memory && (c.keep || (unkept_too && encoded_readback)) && !c.traced && !verify_encode) {
                // Kept on the GPU: converted from the target itself, no copy of it made first.
                const u32 select = (c.reg(CTX::RB_COPY_CONTROL) >> 4) & 7;
                const bool multisampled = t->samples != VK_SAMPLE_COUNT_1_BIT;
                const bool average = multisampled && (select == 6 || (t->samples == VK_SAMPLE_COUNT_2_BIT && select == 4));
                const VkFormat f = t->img.format;
                const u32 words = f == TARGET_FORMAT ? 0 : f == PACKED10_FORMAT ? 1 : f == VK_FORMAT_R16G16B16A16_SFLOAT ? 2
                                : f == VK_FORMAT_R32G32B32A32_SFLOAT ? 3 : f == VK_FORMAT_R32_SFLOAT ? 4 : f == VK_FORMAT_R32G32_SFLOAT ? 5 : ~0u;
                // (One sample's picture: the path below makes it.)
                // XBOX360_DIRECT_RESOLVES=2 (a test): averaged samples left to the host's own resolve, whose rounding differs.
                static const bool no_average = test_env("XBOX360_DIRECT_RESOLVES") && test_env("XBOX360_DIRECT_RESOLVES")[0] == '2';
                if (words != ~0u && !pictured && overwritten_next(n)) {
                    direct_source none{};
                    none.dead = true;
                    const bool placed = encode_resolve(c, r, false, &none);
                    resolves.push_back(r);
                    if (!placed) return fail("xenos renderer: a resolve's GPU copy");
                    goto clears;
                }
                // Into the image of the texture that reads its destination too (by_resolve: planned as the batch's draws were bound), from the
                // target, no decode after it. Its bytes: put off, and read back from that image, where its texels hold the destination's
                // words exactly (gives_back); from the target at once else.
                pending_decode *into = nullptr;
                if (words != ~0u && !pictured && !(average && no_average))
                    for (pending_decode &d : decodes[n + 1])
                        if (d.by_resolve) into = &d;
                if (into) {
                    const target &read = through ? *through : *t;
                    const u32 view = !through ? 0u
                                              : 1u << 24 | (t->msaa == 2 ? 1u << 12 : 0u) | (t->msaa ? 1u << 13 : 0u) | (read.msaa == 2 ? 1u << 14 : 0u) |
                                                    (read.msaa ? 1u << 15 : 0u) | view_code << 16;
                    const u32 source = words | (average ? static_cast<u32>(t->samples) << 4 : 0u) | (multisampled && !average ? select << 8 : 0u) | view;
                    resolve_texture_push push{conversion_of(c, r.float32, false), into->push.kind, into->push.signs, into->push.image_format, into->push.scale, 0};
                    push.to.source = source;
                    direct_source back{};
                    const bool exact = gives_back(*into, back);
                    const bool put_off = exact && picture_encodes && picture_encodes != 2 && lazy_encodes && c.keep && !c.encode_now && !decoded_check;
                    // (One whose bytes are made at once: those put off that read the image's old texels run before.)
                    if (!put_off && !flush_picture_readers(cb, slot.pool, made, into->img.view, c.rect_x, c.rect_y, c.rect_w, c.rect_h))
                        return fail("xenos renderer: a texture's put-off encodes");
                    image_barrier(cb, read.img.handle, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                  VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                    phase(PHASE_ENCODE);
                    direct_source from{};
                    if (put_off) from = back, from.put_off = true;
                    else from.view = read.img.view, from.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, from.pipeline = read.samples != VK_SAMPLE_COUNT_1_BIT ? 1u : 0u, from.source = source;
                    const bool encoded = encode_resolve(c, r, false, &from);
                    resolves.push_back(r);
                    if (!encoded) return fail("xenos renderer: a resolve's GPU copy");
                    phase(PHASE_DECODE);
                    const VkDescriptorSet set = direct_set(resolve_texture_set_layout, {});
                    if (!set) return fail("xenos renderer: a resolve into a texture");
                    const VkDescriptorImageInfo from_target{vk->sampler_nearest, read.img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    const VkDescriptorImageInfo to_texture{VK_NULL_HANDLE, into->words ? into->words : into->img.view, VK_IMAGE_LAYOUT_GENERAL};
                    const VkWriteDescriptorSet writes[2] = {
                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &from_target, nullptr, nullptr},
                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &to_texture, nullptr, nullptr}};
                    vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
                    image_barrier(cb, into->img.handle, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                                  SAMPLING_STAGES, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, resolve_texture_pipelines[(read.samples != VK_SAMPLE_COUNT_1_BIT ? 1 : 0) | (into->words ? 2 : 0)]);
                    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, resolve_texture_layout, 0, 1, &set, 0, nullptr);
                    vkCmdPushConstants(cb, resolve_texture_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
                    vkCmdDispatch(cb, (c.rect_w + 7) / 8, (c.rect_h + 7) / 8, 1);
                    image_barrier(cb, into->img.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, SAMPLING_STAGES);
                    image_barrier(cb, read.img.handle, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
                                  VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                  VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
                    into->done = true;
                    ++textures_by_resolve, textures_by_resolve_put_off += put_off;
                    if (decoded_check && !check_texture(c, *into, exact ? &back : nullptr)) return fail("xenos renderer: a texture's check");
                    phase(PHASE_OTHER);
                    goto clears;
                }
                if (words != ~0u && !(pictured && multisampled && !average) && !(average && no_average)) {
                    // Its picture (single-sampled: copied as it is, the same pixels at the same place): the conversion reads
                    // the picture, put off until something reads the bytes.
                    const auto pic_now = pictured ? pictures.find(resolve_pictures[n].at) : pictures.end();
                    // (Through its tiles' owner: the owner's pixels are its own, above.)
                    const target &pixels = through ? *through : *t;
                    // (Samples averaged: the picture is the host's own resolve of them, whose rounding is the host's, and an encode
                    // put off converts the picture. One made here converts the samples: a step of 255 from the picture's in about
                    // a fifth of the ties. XBOX360_AVERAGED_FROM_PICTURE=1, a test: this one from the picture too.)
                    const bool from_picture = picture_encodes && pictured && (!multisampled || (average && averaged_from_picture && !through)) && pic_now != pictures.end() &&
                                              pic_now->second.img.handle == resolve_pictures[n].img && pic_now->second.img.format == f;
                    const auto picture_copy = [&](VkImageLayout now, VkAccessFlags access, VkPipelineStageFlags stage) {
                        phase(PHASE_READBACK);
                        image_barrier(cb, pixels.img.handle, now, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, access, VK_ACCESS_TRANSFER_READ_BIT, stage, VK_PIPELINE_STAGE_TRANSFER_BIT);
                        to_picture(pixels.img.handle, {static_cast<i32>(c.rect_x), static_cast<i32>(c.rect_y), 0}, average);
                        image_barrier(cb, pixels.img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
                                      VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
                    };
                    if (from_picture) {
                        const bool at_once = picture_encodes == 2 || !(lazy_encodes && c.keep && !c.encode_now);
                        direct_source from{pic_now->second.img.view, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0u, words};
                        from.put_off = !at_once, from.picture_at = resolve_pictures[n].x | resolve_pictures[n].y << 16;
                        if (at_once) {
                            ++encodes_pictured_now;
                            // (At once: the picture's pixels first, those reading its old ones run before.)
                            if (!flush_picture_readers(cb, slot.pool, made, from.view, resolve_pictures[n].x + c.rect_x, resolve_pictures[n].y + c.rect_y, c.rect_w, c.rect_h))
                                return fail("xenos renderer: a picture's put-off encodes");
                            picture_copy(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
                        }
                        phase(PHASE_ENCODE);
                        const bool encoded = encode_resolve(c, r, false, &from);
                        resolves.push_back(r);
                        if (!encoded) return fail("xenos renderer: a resolve's GPU copy");
                        if (!at_once)
                            picture_copy(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
                        phase(PHASE_OTHER);
                        goto clears;
                    }
                    // (Read through the target that owns its tiles: `through`, above.)
                    const target &read = through ? *through : *t;
                    const u32 recode = through ? view_code : 0;
                    const u32 view = !through ? 0u
                                              : 1u << 24 | (t->msaa == 2 ? 1u << 12 : 0u) | (t->msaa ? 1u << 13 : 0u) | (read.msaa == 2 ? 1u << 14 : 0u) |
                                                    (read.msaa ? 1u << 15 : 0u) | recode << 16;
                    image_barrier(cb, read.img.handle, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                  VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                    phase(PHASE_ENCODE);
                    const direct_source from{read.img.view, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, read.samples != VK_SAMPLE_COUNT_1_BIT ? 1u : 0u,
                                             words | (average ? static_cast<u32>(t->samples) << 4 : 0u) | (multisampled && !average ? select << 8 : 0u) | view};
                    // (Converted first: an encode put off that reads the picture's old pixels runs before it; then its own pixels into the picture.)
                    const bool encoded = encode_resolve(c, r, false, &from);
                    resolves.push_back(r);
                    if (!encoded) return fail("xenos renderer: a resolve's GPU copy");
                    if (pictured) {
                        picture_copy(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                    } else {
                        image_barrier(cb, read.img.handle, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
                                      VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
                    }
                    phase(PHASE_OTHER);
                    goto clears;
                }
            }
            if (through) return fail("xenos renderer: a resolve read through its tiles' owner left the direct path");
            if (!make_buffer(VkDeviceSize{c.rect_w} * c.rect_h * pixel_bytes,
                             VK_BUFFER_USAGE_TRANSFER_DST_BIT | (c.gpu_memory ? VK_BUFFER_USAGE_STORAGE_BUFFER_BIT : 0), r.readback))
                return fail("xenos renderer: a resolve's readback buffer could not be made");
            phase(PHASE_READBACK);
            image_barrier(cb, t->img.handle, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkImage source = t->img.handle;
            VkOffset3D at{static_cast<i32>(c.rect_x), static_cast<i32>(c.rect_y), 0};
            if (t->samples != VK_SAMPLE_COUNT_1_BIT) {
                // The samples averaged (copy_sample_select 6; the capture refused the rest).
                image single;
                if (!make_image(c.rect_w, c.rect_h, t->img.format, VK_SAMPLE_COUNT_1_BIT,
                                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, single)) {
                    made.images.push_back(single);
                    return fail("xenos renderer: a resolve's single-sample image could not be made");
                }
                made.images.push_back(single);
                image_barrier(cb, single.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                              VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                // copy_sample_select: 6 the samples averaged (4 on a 2x target, its two), else one
                // sample (the capture refused a 4x target's pairs): read by a compute pass into a
                // buffer, copied into the single-sampled image as the averaging would leave it.
                const u32 select = (c.reg(CTX::RB_COPY_CONTROL) >> 4) & 7;
                if (select == 6 || (t->samples == VK_SAMPLE_COUNT_2_BIT && select == 4)) {
                    VkImageResolve region{};
                    region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    region.srcOffset = at;
                    region.extent = {c.rect_w, c.rect_h, 1};
                    vkCmdResolveImage(cb, t->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, single.handle,
                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                } else {
                    const VkFormat f = t->img.format;
                    const u32 format = f == TARGET_FORMAT ? 0 : f == PACKED10_FORMAT ? 1 : f == VK_FORMAT_R16G16B16A16_SFLOAT ? 2
                                     : f == VK_FORMAT_R32G32B32A32_SFLOAT ? 3 : f == VK_FORMAT_R32_SFLOAT ? 4
                                     : f == VK_FORMAT_R32G32_SFLOAT ? 5 : ~0u;
                    if (format == ~0u) return fail("xenos renderer: one sample of a multisampled target in a host format the sample pass does not write");
                    buffer samples;
                    if (!make_buffer(VkDeviceSize{c.rect_w} * c.rect_h * pixel_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, samples))
                        return fail("xenos renderer: a one-sample resolve's buffer could not be made");
                    made.buffers.push_back(samples);
                    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                    dai.descriptorPool = recording_pool;
                    dai.descriptorSetCount = 1;
                    dai.pSetLayouts = &colour_sample_set_layout;
                    VkDescriptorSet set{};
                    if (vkAllocateDescriptorSets(device, &dai, &set) != VK_SUCCESS) return fail("xenos renderer: a one-sample resolve's descriptors");
                    const VkDescriptorImageInfo image_info{vk->sampler_nearest, t->img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    const VkDescriptorBufferInfo buffer_info{samples.handle, 0, VK_WHOLE_SIZE};
                    VkWriteDescriptorSet writes[2]{};
                    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &image_info, nullptr, nullptr};
                    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buffer_info, nullptr};
                    vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
                    image_barrier(cb, t->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                  VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                    const colour_sample_push push{c.rect_x, c.rect_y, c.rect_w, c.rect_h, select, format};
                    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, colour_sample_pipeline);
                    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, colour_sample_layout, 0, 1, &set, 0, nullptr);
                    vkCmdPushConstants(cb, colour_sample_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
                    vkCmdDispatch(cb, (c.rect_w + 7) / 8, (c.rect_h + 7) / 8, 1);
                    image_barrier(cb, t->img.handle, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT);
                    memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   VK_ACCESS_TRANSFER_READ_BIT);
                    VkBufferImageCopy from{};
                    from.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    from.imageExtent = {c.rect_w, c.rect_h, 1};
                    vkCmdCopyBufferToImage(cb, samples.handle, single.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &from);
                }
                image_barrier(cb, single.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT);
                source = single.handle;
                at = {};
            }
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageOffset = at;
            copy.imageExtent = {c.rect_w, c.rect_h, 1};
            vkCmdCopyImageToBuffer(cb, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r.readback.handle, 1, &copy);
            // Converted (or put off) first: an encode put off that reads the picture's old pixels runs before its own go in.
            phase(PHASE_ENCODE);
            if (pictured && !c.gpu_memory)
                if (const auto pic_now = pictures.find(resolve_pictures[n].at);
                    pic_now != pictures.end() && !flush_picture_readers(cb, slot.pool, made, pic_now->second.img.view, resolve_pictures[n].x + c.rect_x,
                                                                        resolve_pictures[n].y + c.rect_y, c.rect_w, c.rect_h))
                    return fail("xenos renderer: a picture's put-off encodes");
            const bool encoded = !c.gpu_memory || encode_resolve(c, r, false);
            resolves.push_back(r);
            if (!encoded) return fail("xenos renderer: a resolve's GPU copy");
            if (pictured) phase(PHASE_READBACK), to_picture(source, at, false);
            image_barrier(cb, t->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                          VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
            phase(PHASE_OTHER);
            }
        clears:
            if (const VkImage whole = resolve_pictures[n].whole) {
                const VkImage strip = resolve_pictures[n].img;
                phase(PHASE_READBACK);
                image_barrier(cb, strip, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_ACCESS_TRANSFER_READ_BIT, SAMPLING_STAGES | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                image_barrier(cb, whole, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                              SAMPLING_STAGES, VK_PIPELINE_STAGE_TRANSFER_BIT);
                const VkImageCopy region{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {static_cast<i32>(c.rect_x), static_cast<i32>(c.rect_y), 0},
                                         {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {static_cast<i32>(c.strip_x + c.rect_x), static_cast<i32>(c.strip_y + c.rect_y), 0},
                                         {c.rect_w, c.rect_h, 1}};
                vkCmdCopyImage(cb, strip, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, whole, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                image_barrier(cb, strip, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, SAMPLING_STAGES);
                image_barrier(cb, whole, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, SAMPLING_STAGES);
                phase(PHASE_OTHER);
                ++strips_joined;
            }
            if (c.clear_color || c.clear_depth) {
                // The rectangle cleared afterwards, in a pass of its own: the targets' raw bits,
                // R in the colour's low byte; D24S8's depth in bits 8-31, stencil 0-7.
                VkExtent2D extent{};
                const colors only{t};
                const VkFramebuffer fb = framebuffer_for(only, *zt, extent, error);
                if (!fb) return fail("xenos renderer: a framebuffer");
                VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
                rbi.renderPass = pass_for(formats_of(only), zt->msaa);
                rbi.framebuffer = fb;
                // Over the rectangle alone (from the origin: what a tiled GPU loads and stores).
                rbi.renderArea = {{0, 0},
                                  {std::clamp(c.rect_x + c.rect_w, 1u, extent.width), std::clamp(c.rect_y + c.rect_h, 1u, extent.height)}};
                phase(phase_note{PHASE_CLEAR, static_cast<u8>(zt->samples), static_cast<u16>(extent.width), static_cast<u16>(extent.height), 1,
                                 static_cast<u32>((t ? t->img.format & 0xff : 0) | (zt->img.format & 0xff) << 24)});
                vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
                {
                    const target *two[2] = {t, zt};
                    census_pass(1, extent, two, 2);
                }
                ++recording_makeup[2];
                VkClearAttachment clears[2]{};
                u32 count = 0;
                if (c.clear_color) {
                    const u32 v = c.reg(CTX::RB_COLOR_CLEAR);
                    clears[count].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                    clears[count].colorAttachment = 0;
                    if (t->img.format == VK_FORMAT_R32_SFLOAT) {
                        clears[count].clearValue.color.float32[0] = std::bit_cast<float>(v); // the raw 32 bits
                    } else if (t->img.format == VK_FORMAT_R32G32_SFLOAT) {
                        // 32:32 float: red RB_COLOR_CLEAR_LO's 32 bits, green RB_COLOR_CLEAR's (the
                        // 64-bit targets' order, inferred).
                        clears[count].clearValue.color.float32[0] = std::bit_cast<float>(c.reg(CTX::RB_COLOR_CLEAR_LO));
                        clears[count].clearValue.color.float32[1] = std::bit_cast<float>(v);
                        report_unmodelled("xenos renderer", "a 32:32 float target's clear: red RB_COLOR_CLEAR_LO, green RB_COLOR_CLEAR "
                                                            "(the order inferred; only equal words are sure)", v ^ c.reg(CTX::RB_COLOR_CLEAR_LO));
                    } else if (const u32 g = (c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf; g == 2 || g == 3 || g == 0xc) {
                        // 2:10:10:10: red, green and blue (bits 0-9, 10-19, 20-29) 7e3, or unsigned
                        // normalised (2); alpha 2 bits.
                        for (u32 i = 0; i < 3; ++i)
                            clears[count].clearValue.color.float32[i] =
                                g == 2 ? static_cast<float>((v >> (10 * i)) & 0x3ff) / 1023.0f : from_7e3((v >> (10 * i)) & 0x3ff);
                        clears[count].clearValue.color.float32[3] = static_cast<float>(v >> 30) / 3.0f;
                    } else if (const u32 g16 = (c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf; g16 == 4 || g16 == 6) {
                        // 16:16 (32 bits): red bits 0-15, green 16-31; half floats, or fixed point
                        // over -32 to 32 (inferred from the 64-bit targets' order).
                        for (u32 i = 0; i < 2; ++i) {
                            const u16 h = static_cast<u16>(v >> (16 * i));
                            clears[count].clearValue.color.float32[i] = g16 == 4 ? std::max(-1.0f, static_cast<i16>(h) / 32767.0f) * 32.0f : half_to_float(h);
                        }
                        clears[count].clearValue.color.float32[2] = clears[count].clearValue.color.float32[3] = 0.0f;
                        report_unmodelled("xenos renderer", "a 16:16 target's clear: red bits 0-15, green 16-31 of RB_COLOR_CLEAR (inferred)");
                    } else if (t->img.format == VK_FORMAT_R16G16B16A16_SFLOAT || t->img.format == VK_FORMAT_R32G32B32A32_SFLOAT) {
                        // 64 bits: RB_COLOR_CLEAR_LO red (bits 0-15) and green, RB_COLOR_CLEAR blue and
                        // alpha; half floats, or fixed point over -32 to 32.
                        const u64 v64 = u64{v} << 32 | c.reg(CTX::RB_COLOR_CLEAR_LO);
                        const bool fixed = ((c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf) == 5;
                        for (u32 i = 0; i < 4; ++i) {
                            const u16 h = static_cast<u16>(v64 >> (16 * i));
                            clears[count].clearValue.color.float32[i] = fixed ? std::max(-1.0f, static_cast<i16>(h) / 32767.0f) * 32.0f : half_to_float(h);
                        }
                        report_unmodelled("xenos renderer", "a 64-bit target's clear: red and green from RB_COLOR_CLEAR_LO, blue and alpha from "
                                                            "RB_COLOR_CLEAR (the halves' order a guess; only equal halves are sure)", v ^ c.reg(CTX::RB_COLOR_CLEAR_LO));
                    } else
                        for (u32 i = 0; i < 4; ++i) clears[count].clearValue.color.float32[i] = static_cast<float>((v >> (8 * i)) & 0xff) / 255.0f;
                    ++count;
                }
                if (c.clear_depth) {
                    const u32 v = c.reg(CTX::RB_DEPTH_CLEAR);
                    clears[count].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
                    // D24FS8 (RB_DEPTH_INFO bit 16): bits 8-31 a 20e4 float.
                    const float d = ((c.reg(CTX::RB_DEPTH_INFO) >> 16) & 1) ? std::min(1.0f, from_20e4(v >> 8))
                                                                             : static_cast<float>(v >> 8) / 16777215.0f;
                    clears[count].clearValue.depthStencil = {d, v & 0xff};
                    ++count;
                }
                const VkClearRect rect{{{static_cast<i32>(c.rect_x), static_cast<i32>(c.rect_y)},
                                        {std::min(c.rect_w, extent.width - std::min(c.rect_x, extent.width)),
                                         std::min(c.rect_h, extent.height - std::min(c.rect_y, extent.height))}},
                                       0, 1};
                if (rect.rect.extent.width && rect.rect.extent.height) vkCmdClearAttachments(cb, count, clears, 1, &rect);
                vkCmdEndRenderPass(cb);
                phase(PHASE_OTHER);
            }
            continue;
        }

        // A draw.
        // The kept vertex buffers it brings the bytes of (vertex_keys with a copy): made once, first,
        // whether or not it is drawn (a later command names them without their bytes).
        std::array<u8, 96> streams;
        u32 stream_count = 0;
        for (u32 w = 0; w < 3; ++w)
            for (u32 left = c.vertex_slots[w]; left; left &= left - 1) streams[stream_count++] = static_cast<u8>(32 * w + static_cast<u32>(std::countr_zero(left)));
        for (u32 s = 0; s < stream_count; ++s) {
            const u32 slot = streams[s];
            const u64 key = c.vertex_keys[slot];
            const i32 m = c.vertices[slot];
            if (!key || m < 0 || kept_buffers.find(key)) continue;
            const auto &bytes = c.memory[static_cast<size_t>(m)].bytes;
            kept_buffer k;
            k.bytes = static_cast<u32>(bytes.size() & ~size_t{3});
            if (!make_slice(std::max<u32>(k.bytes, 4), k) && !make_buffer(std::max<VkDeviceSize>(k.bytes, 4), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, k.b))
                return fail("xenos renderer: a kept vertex buffer could not be made");
            std::memcpy(k.b.mapped, bytes.data(), k.bytes);
            vmaFlushAllocation(vk->allocator, k.b.allocation, k.offset, k.arena >= 0 ? VkDeviceSize{k.bytes} : VK_WHOLE_SIZE);
            kept_buffers.put(key, std::move(k));
            ++kept_made;
        }
        // And the kept indices it brings the bytes of (index_key with a copy), as early: a draw left out below (its
        // pipeline not built yet) must still leave them for the draws that name them after. A draw's own buffer of
        // them, converted each time, had been ~170,000 buffers a second in Red Dead Redemption's town.
        if (c.index_key && c.indices >= 0 && !kept_index_buffers.find(c.index_key)) {
            kept_buffer k;
            k.bytes = (c.initiator >> 16) * 4;
            if (!make_buffer(std::max<VkDeviceSize>(k.bytes, 4), VK_BUFFER_USAGE_INDEX_BUFFER_BIT, k.b))
                return fail("xenos renderer: a kept index buffer could not be made");
            converted_indices(c, static_cast<u32 *>(k.b.mapped));
            vmaFlushAllocation(vk->allocator, k.b.allocation, 0, VK_WHOLE_SIZE);
            kept_index_buffers.put(c.index_key, std::move(k));
            ++index_made;
        }
        // Its shaders, its pipeline: one not built yet (async_pipelines) queued, the draw left out.
        u32 interpolators, param_gen;
        draw_inputs(c, interpolators, param_gen);
        pipeline_async = true;
        pipeline_not_ready = false;
        leaving_out = !may_leave.empty() && may_leave[n];
        open_given = mixed_given = whole_given = false; // (pipeline() says so of what it gives; not of `ahead`'s)
        bool rounds = depth_rounds(c, zt);
        VkPipeline own_pipeline = interp_mode == 2 ? VK_NULL_HANDLE : ahead[n] && !rounds ? ahead[n] : pipeline(c, interpolators, param_gen, error, nullptr, rounds);
        pipeline_async = false;
        // Not built yet (or XBOX360_SHADER_INTERP=all): drawn by the shader interpreter where it can
        // run the draw's shaders, its own pipeline still being built for the next time.
        bool interpreted = false, interp_kills = true, waited_linked = false;
        u32 interp_steps_of[4]{}, interp_weights[2]{};
        if (!own_pipeline && (pipeline_not_ready || interp_mode == 2) && interp_mode &&
            interp_program(*c.vs, interp_steps_of[0], interp_steps_of[1], interp_weights[0], c.loops.data()) &&
            interp_program(*c.ps, interp_steps_of[2], interp_steps_of[3], interp_weights[1], c.loops.data())) {
            // Its state's pipeline built here when the compile threads do not have it yet, the draw
            // drawn by it, not left out (XBOX360_INTERP_LEAVE_OUT=1: left out while they build it, as
            // before). A boot with an empty pack (a game's first) left the boot animation's first
            // draws out, both their own pipelines and the interpreter's still compiling, and half a
            // second later it declared the GPU hung and halted every processor (Deus Ex, about one
            // boot in 8-16 of fresh packs). The interpreter's states are few (by colour format,
            // blend, write mask and sample count): ~110 ms each the first time, ~1 ms after (Metal's
            // own cache).
            static const bool leave_out = INTERP_BUILT_AHEAD || test_env("XBOX360_INTERP_LEAVE_OUT") != nullptr;
            bool interp_waiting = false;
            own_pipeline = interp_pipeline(c, interp_kills, error, nullptr, (interp_mode == 2 || !leave_out) ? nullptr : &interp_waiting, rounds);
            if (!own_pipeline && !interp_waiting) return fail(error.c_str());
            interpreted = own_pipeline != VK_NULL_HANDLE;
            if (interpreted) {
                if (pixels_idle(interp_state, c)) interp_weights[1] = 0; // (none of its pixel steps run)
                // Its cost at most (INTERP_BOUND): the window scissor no wider than the surface, nor more than the
                // EDRAM's 2,621,440 samples.
                const u32 tl = c.reg(CTX::PA_SC_WINDOW_SCISSOR_TL), br = c.reg(CTX::PA_SC_WINDOW_SCISSOR_BR);
                const u64 across = std::min<u64>((br & 0x7fff) > (tl & 0x7fff) ? (br & 0x7fff) - (tl & 0x7fff) : 0, c.reg(CTX::RB_SURFACE_INFO) & 0x3fff);
                const u64 down = ((br >> 16) & 0x7fff) > ((tl >> 16) & 0x7fff) ? ((br >> 16) & 0x7fff) - ((tl >> 16) & 0x7fff) : 0;
                const u64 cost = (std::min<u64>(across * down, 2621440) * interp_weights[1] * INTERP_SHARE[1][interp_state_sizes[1]] +
                                  u64{c.initiator >> 16} * interp_weights[0] * INTERP_SHARE[0][interp_state_sizes[0]]) / 32;
                const u32 depth_control = c.reg(CTX::RB_DEPTHCONTROL); // (bit 1: tested, 2: written)
                const u32 fewest = !(depth_control & 2) ? INTERP_PASS_VERTICES : !(depth_control & 4) ? INTERP_VOLUME_VERTICES : INTERP_OBJECT_VERTICES;
                const bool object = fast_linking && (c.initiator & 0x3f) != 8 && (c.initiator >> 16) > fewest && !objects_wait;
                static const u64 bound = [] {
                    const char *e = test_env("XBOX360_INTERP_BOUND");
                    return e ? std::strtoull(e, nullptr, 0) : INTERP_BOUND;
                }();
                if (leaving_out && interp_cost + cost > INTERP_BOUND_UNREADY) {
                    // (Its own pipeline is queued already: pipeline() above.)
                    interpreted = false;
                    own_pipeline = VK_NULL_HANDLE;
                    pipeline_not_ready = true;
                } else if (const VkPipeline linked_now = !object && fast_linking && interp_mode == 1 && interp_cost_quads + cost > INTERP_BATCH_LINKED
                                                             ? linked_waited(c, interpolators, param_gen, nullptr, rounds, std::max<u64>(cost * INTERP_UNIT_NS, 1))
                                                             : VK_NULL_HANDLE) {
                    interpreted = false;
                    own_pipeline = linked_now;
                    waited_linked = true;
                } else if (bound && cost > 4 * bound * (object ? INTERP_OBJECT_PART : 1)) {
                    // Alone four times the bound: not the interpreter's. Its own pipeline is built here, or waited for where a
                    // compile thread has begun it.
                    const auto from = std::chrono::steady_clock::now();
                    interpreted = false;
                    own_pipeline = general_waited(c, interpolators, param_gen, rounds);
                    if (!own_pipeline) own_pipeline = pipeline(c, interpolators, param_gen, error, nullptr, rounds);
                    if (!own_pipeline) return fail(error.c_str());
                    ++job_now.costly;
                    if (++interp_costly <= 20) {
                        char stamp[16];
                        wall_stamp(stamp);
                        const u32 surface = c.reg(CTX::RB_SURFACE_INFO), colour = c.reg(CTX::color_info(0));
                        std::fprintf(stderr, "[xenos] %s a draw too costly for the shader interpreter (%llu, the bound %llu) waited %.1f ms for its own pipeline "
                                     "(pixel shader %016llx of %u steps over %llux%llu, %u vertices; surface pitch %u, MSAA %u, colour targets %x, the first's "
                                     "format %u at tile %u, depth at %u)\n",
                                     stamp, static_cast<unsigned long long>(cost), static_cast<unsigned long long>(bound),
                                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count(),
                                     static_cast<unsigned long long>(c.ps->hash), interp_steps_of[3], static_cast<unsigned long long>(across),
                                     static_cast<unsigned long long>(down), c.initiator >> 16, surface & 0x3fff, (surface >> 16) & 3, c.color_targets(),
                                     (colour >> 16) & 0xf, colour & 0xfff, c.reg(CTX::RB_DEPTH_INFO) & 0xfff);
                    }
                } else {
                    ++interp_draws;
                    ++job_now.interpreted, job_now.cost += cost;
                    if (pack && !fast_linking) {
                        const recipe own = recipe_of(c, interpolators, param_gen, nullptr, rounds);
                        const u64 likely = interp_estimate(c, !pixels_idle(own, c));
                        batch_interpreted[(general_for(own, c) ? general_at(own) : own).key()] += likely;
                    }
                    if (times.each) was_interpreted.resize(std::max(was_interpreted.size(), n + 1)), was_interpreted[n] = 1;
                    // Over the bound with those before it: they are submitted, and this draw is the first of a further part.
                    if (bound && interp_cost && interp_cost + cost > bound) {
                        if (current) {
                            vkCmdEndRenderPass(cb);
                            current = VK_NULL_HANDLE;
                            phase(PHASE_OTHER);
                            ++times.pass_ends[5];
                        }
                        vkEndCommandBuffer(cb);
                        helpers_finish(); // the textures' texels, all in their staging buffers
                        static const bool paced = !test_env("XBOX360_INTERP_PACED") || test_env("XBOX360_INTERP_PACED")[0] != '0';
                        const u32 mine = parts & 1;
                        if (paced) part_done(mine); // (an earlier batch's)
                        if (!submit(cb, paced ? part_fences[mine] : VK_NULL_HANDLE, error)) {
                            release();
                            for (auto &r : resolves) free_buffer(r.readback), free_buffer(r.stencil), free_buffer(r.encoded);
                            return false;
                        }
                        part_fence_used[mine] = paced, part_handed[mine] = handed;
                        // The GPU is let come to the last but one part before more is recorded (part_fences). (And every further
                        // command buffer used: the GPU done with them, then the first again.)
                        if (paced) part_done(mine ^ 1);
                        else if (parts && parts % in_flight::MORE == 0) queue_idle();
                        cb = begin_batch(slot, 1 + parts % in_flight::MORE);
                        ++parts;
                        phase_cb = stamp.cb = cb;
                        interp_cost = 0;
                        ++interp_parts;
                        ++job_now.parts;
                    }
                    interp_cost += cost, interp_cost_all += cost;
                    if (!object) interp_cost_quads += cost;
                }
            }
        }
        if (!own_pipeline && interp_mode == 2 && !pipeline_not_ready) own_pipeline = pipeline(c, interpolators, param_gen, error, nullptr, rounds);
        if (!own_pipeline && pipeline_not_ready && left_wait_ms && !leaving_out) own_pipeline = pipeline_waited(c, interpolators, param_gen, nullptr, left_wait_ms, rounds);
        if (!own_pipeline && pipeline_not_ready) {
            ++draws_left_out;
            ++job_now.left_out;
            // Inside an occlusion query, the draw left out is counted visible (1,000 samples, as one
            // past the pool's queries): it had added none, so the game read its object hidden and
            // left it undrawn (Unreal Engine 3's culling: Mass Effect's Normandy walk drawn as space
            // and a floor panel or two while its pipelines were built).
            if (c.count && slot.samples) slot.zpd.push_back({true, ~0u, 0, 0, 1000});
            if (left_out_lines < 200) {
                ++left_out_lines;
                char stamp[16];
                wall_stamp(stamp);
                std::fprintf(stderr, "[xenos] %s a draw left out: its pipeline is being built (%llu left out so far)\n", stamp,
                             static_cast<unsigned long long>(draws_left_out));
            }
            continue;
        }
        if (!own_pipeline) return fail("xenos renderer: a draw's shaders or pipeline");

        // Its vertex buffers (the kept ones it brings were made above, before its pipeline); where every
        // stream it reads is in one kept buffer, that buffer bound as it is (the common case: no copy at
        // all); else its streams one after another in a buffer of its own.
        std::array<u32, 96> vertex_base{};
        u64 one_key = 0;
        bool one_kept = true, any_stream = false;
        for (u32 s = 0; s < stream_count && one_kept; ++s) {
            const u32 slot = streams[s];
            if (c.vertices[slot] < 0 && !c.vertex_keys[slot]) continue;
            any_stream = true;
            const u64 key = c.vertex_keys[slot];
            if (!key || (one_key && key != one_key)) one_kept = false;
            else one_key = key;
        }
        buffer vertices = dummy_vertices, constants;
        const kept_buffer *const kept_one = one_kept && any_stream ? kept_buffers.find(one_key) : nullptr;
        if (const auto g = gathered_draws.find(n); g != gathered_draws.end()) {
            vertices = g->second.vertices;
            vertex_base = g->second.base;
        } else if (kept_one) {
            vertices = kept_one->b;
            // (Its place in its arena: 0 for a buffer of its own.)
            const u32 at = kept_one->offset / 4;
            for (u32 s = 0; s < stream_count; ++s)
                if (const u32 slot = streams[s]; c.vertex_keys[slot]) vertex_base[slot] = at - c.vertex_skip[slot];
            ++kept_binds;
        } else if (any_stream) {
            // Each stream's bytes: its copy, or a kept buffer's (which the batch's earlier commands made).
            struct source {
                const u8 *bytes;
                size_t size;
                u32 placed;
                kept_buffer *kept{};
                u32 offset{}; // in the arena
            };
            std::vector<std::pair<std::pair<i32, u64>, source>> sources;
            u32 words = 0;
            for (u32 s = 0; s < stream_count; ++s) {
                const u32 slot = streams[s];
                const i32 m = c.vertices[slot];
                const u64 key = c.vertex_keys[slot];
                if (m < 0 && !key) continue;
                const std::pair<i32, u64> id{m >= 0 ? m : -1, m >= 0 ? 0 : key};
                auto it = std::find_if(sources.begin(), sources.end(), [&](const auto &e) { return e.first == id; });
                if (it == sources.end()) {
                    source src{};
                    if (m >= 0) {
                        src.bytes = c.memory[static_cast<size_t>(m)].bytes.data();
                        src.size = c.memory[static_cast<size_t>(m)].bytes.size() & ~size_t{3};
                    } else if (kept_buffer *const k = kept_buffers.find(key)) {
                        src.bytes = static_cast<const u8 *>(k->b.mapped);
                        src.size = k->bytes;
                        src.kept = k;
                    } else {
                        // The command processor counts it held and this cache lacks it: never expected.
                        if (kept_missing++ < 8)
                            std::fprintf(stderr, "xenos renderer: a draw named kept vertex buffer %016llx, which the renderer lacks: drawn from zeros\n",
                                         static_cast<unsigned long long>(key));
                        src.bytes = nullptr;
                        src.size = std::max<size_t>(4, size_t{c.vertex_bytes[slot]} & ~size_t{3});
                    }
                    src.placed = words;
                    words += static_cast<u32>(src.size / 4);
                    sources.push_back({id, src});
                    it = sources.end() - 1;
                }
                // Moved back by the words the capture left out: the shader's word addresses wrap.
                vertex_base[slot] = it->second.placed - c.vertex_skip[slot];
            }
            // Read where they are, all in one arena: the one that holds the most of them, a kept buffer it lacks put there too, to
            // stay; bytes of the draw's own in a slice let go with the batch. Only where no arena has the room are they copied
            // into a buffer for the draw. (Every draw over two kept buffers had been: 92 GB of vertices in Rise of the Tomb
            // Raider's first ten minutes, a sixth of this thread's time.) XBOX360_ARENA_DRAWS=0 (a test switch): so still.
            static const bool arena_draws = !(test_env("XBOX360_ARENA_DRAWS") && test_env("XBOX360_ARENA_DRAWS")[0] == '0');
            i32 bound_arena = -1;
            if (arena_draws && words && !vertex_arenas.empty()) {
                const u32 arenas = static_cast<u32>(std::min<size_t>(vertex_arenas.size(), 32));
                std::array<u64, 32> holds{};
                for (const auto &[id, src] : sources)
                    if (src.kept) {
                        if (src.kept->arena >= 0 && src.kept->arena < 32) holds[static_cast<u32>(src.kept->arena)] += src.size;
                        for (const auto &o : src.kept->also)
                            if (o.arena < 32) holds[o.arena] += src.size;
                    }
                std::array<u32, 32> order;
                for (u32 a = 0; a < arenas; ++a) order[a] = arenas - 1 - a;
                std::stable_sort(order.begin(), order.begin() + arenas, [&](u32 a, u32 b) { return holds[a] > holds[b]; });
                for (u32 n_arena = 0; n_arena < arenas && bound_arena < 0; ++n_arena) {
                    const u32 a = order[n_arena];
                    const buffer &arena = vertex_arenas[a].b;
                    bool all = true;
                    for (auto &[id, src] : sources) {
                        if (src.kept) {
                            if (src.kept->arena == static_cast<i32>(a)) {
                                src.offset = src.kept->offset;
                                continue;
                            }
                            if (const auto o = std::ranges::find(src.kept->also, a, &kept_buffer::place::arena); o != src.kept->also.end()) {
                                src.offset = o->offset;
                                continue;
                            }
                        }
                        VmaVirtualAllocation slice{};
                        if (!slice_in(a, static_cast<u32>(src.size), src.offset, slice)) {
                            all = false;
                            break;
                        }
                        u8 *const to = static_cast<u8 *>(arena.mapped) + src.offset;
                        if (src.bytes) std::memcpy(to, src.bytes, src.size);
                        else std::memset(to, 0, src.size);
                        vmaFlushAllocation(vk->allocator, arena.allocation, src.offset, src.size);
                        if (src.kept) src.kept->also.push_back({a, src.offset, slice}), ++kept_again;
                        else made.slices.emplace_back(a, slice);
                    }
                    if (all) bound_arena = static_cast<i32>(a);
                }
            }
            if (bound_arena >= 0) {
                vertices = vertex_arenas[static_cast<u32>(bound_arena)].b;
                for (u32 s = 0; s < stream_count; ++s) {
                    const u32 slot = streams[s];
                    const i32 m = c.vertices[slot];
                    const u64 key = c.vertex_keys[slot];
                    if (m < 0 && !key) continue;
                    const std::pair<i32, u64> id{m >= 0 ? m : -1, m >= 0 ? 0 : key};
                    const auto it = std::find_if(sources.begin(), sources.end(), [&](const auto &e) { return e.first == id; });
                    vertex_base[slot] = it->second.offset / 4 - c.vertex_skip[slot];
                }
                ++kept_spread;
            } else if (words) {
                if (!make_buffer(VkDeviceSize{words} * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, vertices))
                    return fail("xenos renderer: a draw's vertex buffer could not be made");
                made.buffers.push_back(vertices);
                for (const auto &[id, src] : sources) {
                    u8 *to = static_cast<u8 *>(vertices.mapped) + 4 * size_t{src.placed};
                    if (src.bytes) std::memcpy(to, src.bytes, src.size);
                    else std::memset(to, 0, src.size);
                }
                vmaFlushAllocation(vk->allocator, vertices.allocation, 0, VK_WHOLE_SIZE);
            }
            if (bound_arena < 0) ++kept_gathered;
        }
        VkDeviceSize constants_at = 0;
        if (const auto b = laid_blocks.find(n); b != laid_blocks.end()) {
            constants = b->second.blocks;
            constants_at = b->second.at;
        } else {
            if (chunk_used == chunk_blocks) {
                if (!make_buffer(VkDeviceSize{BLOCK_STRIDE} * chunk_blocks, WRITTEN_ONCE, constants_chunk))
                    return fail("xenos renderer: a buffer of draws' constants could not be made");
                made.buffers.push_back(constants_chunk);
                chunk_used = 0;
            }
            constants = constants_chunk;
            constants_at = VkDeviceSize{BLOCK_STRIDE} * chunk_used++;
        }
        auto *k = static_cast<u8 *>(constants.mapped) + constants_at;
        // By the thread that makes the batch's commands, where the batch is kept for it.
        if (recorder && recorder->recording() && batch_owner.get() == &commands) {
            if (kept_for_batch.empty()) kept_for_batch.push_back(batch_owner);
            const u32 *base = recorder->keep(vertex_base.data(), vertex_base.size()), *binding = recorder->keep(textures[n].binding.data(), 32);
            const X::render_command *const soon = n + 2 < commands.size() ? &commands[n + 2] : nullptr, *const later = n + 5 < commands.size() ? &commands[n + 5] : nullptr;
            recorder->put([k, base, binding, from = &c, soon, later, gamma = gamma_as_linear, nudged = nudged_reads, layouts = open_layouts, allocator = vk->allocator, allocation = constants.allocation, constants_at](VkCommandBuffer) {
                if (later) later->ahead_of_block();
                if (soon) soon->ahead_constants();
                write_constants(k, *from, base, binding, gamma, nudged, layouts);
                vmaFlushAllocation(allocator, allocation, constants_at, CONSTANT_BYTES);
            });
        } else {
            write_constants(k, c, vertex_base.data(), textures[n].binding.data(), gamma_as_linear, nudged_reads, open_layouts);
            vmaFlushAllocation(vk->allocator, constants.allocation, constants_at, CONSTANT_BYTES);
        }

        VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dai.descriptorPool = slot.pool;
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &set_layout;
        VkDescriptorSet sets[2]{};
        const u32 constants_offset = static_cast<u32>(constants_at);
        const u64 set_key = (reinterpret_cast<u64>(vertices.handle) * 0x9e3779b97f4a7c15ull) ^ reinterpret_cast<u64>(constants.handle);
        const auto known = draw_sets.find(set_key);
        const bool set_known = known != draw_sets.end() && known->second.vertices == vertices.handle && known->second.constants == constants.handle;
        if (set_known) sets[0] = known->second.set, ++draw_sets_reused;
        else if (vkAllocateDescriptorSets(device, &dai, &sets[0]) != VK_SUCCESS) return fail("xenos renderer: a draw's descriptor set");
        else draw_sets[set_key] = {vertices.handle, constants.handle, sets[0]}, ++draw_sets_made;
        const VkDescriptorBufferInfo vertex_info{vertices.handle, 0, VK_WHOLE_SIZE}, constant_info{constants.handle, 0, CONSTANT_BYTES};
        VkWriteDescriptorSet writes[3]{};
        for (auto &w : writes) {
            w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w.dstSet = sets[0];
        }
        writes[0].dstBinding = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[0].pBufferInfo = &vertex_info;
        writes[1].dstBinding = 1;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
        writes[1].pBufferInfo = &constant_info;
        u32 write_count = 2;
        auto &images = textures[n].images;
        const u32 images_used = textures[n].used;
        const auto same = [&images, images_used](const texture_set &of) {
            const auto &held = of.images;
            if (of.used != images_used) return false;
            for (u32 i = 0; i < images_used; ++i)
                if (held[i].sampler != images[i].sampler || held[i].imageView != images[i].imageView ||
                    held[i].imageLayout != images[i].imageLayout)
                    return false;
            return true;
        };
        const u64 images_hash = images_key(images, images_used);
        if (const auto at = texture_set_at.find(images_hash); at != texture_set_at.end() && same(texture_sets[at->second]))
            sets[1] = texture_sets[at->second].set;
        if (!sets[1]) {
            dai.pSetLayouts = &texture_set_layout;
            if (vkAllocateDescriptorSets(device, &dai, &sets[1]) != VK_SUCCESS)
                return fail("xenos renderer: a draw's texture descriptor set");
            texture_set_at[images_hash] = texture_sets.size();
            // (The bindings none of its textures takes: black.)
            std::fill(images.begin() + images_used, images.end(), VkDescriptorImageInfo{dummy_sampler, dummy_texture.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
            texture_sets.push_back({images, images_used, sets[1]});
            writes[2].dstSet = sets[1];
            writes[2].dstBinding = 0;
            writes[2].descriptorCount = texture_bindings;
            writes[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[2].pImageInfo = images.data();
            write_count = 3;
        }
        // A known set's two writes left out: the texture set's alone where it is new.
        if (const u32 skip = set_known ? 2u : 0u; write_count > skip) vkUpdateDescriptorSets(device, write_count - skip, writes + skip, 0, nullptr);

        {
            // The pixels it may write (the window scissor, moved by the window offset unless its bit
            // 31 says not), brought up to date from the targets that last wrote those tiles of EDRAM.
            const u32 off = c.reg(CTX::PA_SC_WINDOW_OFFSET), tl = c.reg(CTX::PA_SC_WINDOW_SCISSOR_TL), br = c.reg(CTX::PA_SC_WINDOW_SCISSOR_BR);
            const i32 ox = (tl >> 31) ? 0 : signed15(off), oy = (tl >> 31) ? 0 : signed15(off >> 16);
            const i32 sx0 = static_cast<i32>(tl & 0x7fff) + ox, sy0 = static_cast<i32>((tl >> 16) & 0x7fff) + oy;
            i32 sx1 = static_cast<i32>(br & 0x7fff) + ox, sy1 = static_cast<i32>((br >> 16) & 0x7fff) + oy;
            // A screen-space draw's own extent where the CP found it (render_command::extent_x1).
            if (c.extent_x1 && (extent_use() & 2)) sx1 = std::min(sx1, static_cast<i32>(c.extent_x1)), sy1 = std::min(sy1, static_cast<i32>(c.extent_y1));
            const auto end_pass = [&] {
                if (current) {
                    vkCmdEndRenderPass(cb);
                    current = VK_NULL_HANDLE;
                    phase(PHASE_OTHER);
                    ++times.pass_ends[2];
                }
            };
            // The pixels a single rectangle reaches, where it reaches none outside its cover (render_command::cover_exact): only
            // their tiles are readied for it, not all the scissor's (a strip 8 rows tall drawn into a 640x368 target had every
            // tile of the target carried over from the one that wrote them last). XBOX360_COVER_BOUND=0: the scissor's.
            static const bool bound_off = test_env("XBOX360_COVER_BOUND") && test_env("XBOX360_COVER_BOUND")[0] == '0';
            const bool bounded = !bound_off && c.cover_exact && c.cover_x1 > c.cover_x0 && c.cover_y1 > c.cover_y0;
            const i32 rx0 = bounded ? std::max(sx0, c.cover_x0) : sx0, ry0 = bounded ? std::max(sy0, c.cover_y0) : sy0;
            const i32 rx1 = bounded ? std::min(sx1, c.cover_x1) : sx1, ry1 = bounded ? std::min(sy1, c.cover_y1) : sy1;
            // What it writes over whole: a screen-space rectangle (render_command::cover_x0: Direct3D's clears) whose every
            // pixel passes, and no colour blended or masked; its tiles' old bytes are brought from no other target.
            // XBOX360_COVERED=0: brought, as before 2026-12-16.
            static const bool covered_off = test_env("XBOX360_COVERED") && test_env("XBOX360_COVERED")[0] == '0';
            const u32 dc = c.reg(CTX::RB_DEPTHCONTROL), colorcontrol = c.reg(CTX::RB_COLORCONTROL), mode = c.reg(CTX::RB_MODECONTROL) & 7;
            const bool z_passes = !(dc & 2) || ((dc >> 4) & 7) == 7, stencil_passes = !(dc & 1) || (!(dc & 0x80) && ((dc >> 8) & 7) == 7);
            const bool every_pixel = !covered_off && c.cover_x1 > c.cover_x0 && z_passes && stencil_passes && !(c.reg(CTX::PA_SU_SC_MODE_CNTL) & 3) &&
                                     ((c.reg(CTX::PA_CL_CLIP_CNTL) >> 16 & 1) || vk->depth_clamp) && !(c.ps && mode != 5 && c.ps->kills) && !(colorcontrol & 0x18) &&
                                     !interpreted;
            const pixel_rect covered = every_pixel ? pixel_rect{std::max(c.cover_x0, sx0), std::max(c.cover_y0, sy0), std::min(c.cover_x1, sx1), std::min(c.cover_y1, sy1)}
                                                   : pixel_rect{};
            // A clear of whole tiles is not drawn: they hold its value (edram_fills) until a target uses them. (Direct3D clears
            // through a 4x multisampled view of half the size, four samples a pixel: drawn there, then carried over sample by
            // sample into the target the game goes on with. In Rise of the Tomb Raider ~19 a picture, an eighth of the GPU's
            // time; and a depth target drawn whole that way is not one the GPU knows as cleared: it compared every pixel's depth
            // after, where it skips blocks of them at once.) XBOX360_FILLS=0 (a test switch): drawn.
            // Not the depth of a multisampled target in the 20e4 format: cleared so it is held compressed, and AMD's Vega gives such
            // depths back a last bit apart, not the same ones each run, which that format's steps are fine enough to show where two
            // surfaces all but meet (Red Dead Redemption's town, 2x). Known by the next draw there that is no clear, or by
            // one before.
            static const bool fills_on = !(test_env("XBOX360_FILLS") && test_env("XBOX360_FILLS")[0] == '0') && !test_env("XBOX360_DUMP");
            const u32 z_op = (dc >> 14) & 7;
            zt->drawn |= !c.flat;
            if (zt->words() && (dc & 6) == 6 && (c.flat & X::render_command::FLAT_DEPTH)) words_cleared(*zt, covered.x0, covered.y0, covered.x1, covered.y1);
            const bool writes_z = (dc & 6) == 6, stencils = dc & 1,
                       z_fills = writes_z && stencils && (z_op == 1 || z_op == 2) && ((c.reg(CTX::RB_STENCILREFMASK) >> 16) & 0xff) == 0xff && (c.flat & X::render_command::FLAT_DEPTH);
            // XBOX360_FILL_LOG=n (a debugging aid): the first n single rectangles drawn all the same, with what they are.
            static long fill_log = test_env("XBOX360_FILL_LOG") ? std::atol(test_env("XBOX360_FILL_LOG")) : 0;
            const auto drawn = [&](const char *how) {
                if (fill_log <= 0 || c.cover_x1 <= c.cover_x0) return;
                --fill_log;
                std::fprintf(stderr, "[xenos fill] drawn (%s): flat %u every pixel %d rect %d,%d-%d,%d depth control %08x stencil %08x z %g base %u pitch %u msaa %u format %u; colour mask "
                                     "%08x mode %u format %u base %u pitch %u %g %g %g %g blend %08x; ps %016llx vs %016llx\n",
                             how, c.flat, every_pixel, c.cover_x0, c.cover_y0, c.cover_x1, c.cover_y1, dc, c.reg(CTX::RB_STENCILREFMASK), c.flat_z, zt->base, zt->pitch, zt->msaa,
                             (c.reg(CTX::RB_DEPTH_INFO) >> 16) & 1, c.reg(CTX::RB_COLOR_MASK), mode, ts[0] ? ts[0]->format : 99, ts[0] ? ts[0]->base : 0, ts[0] ? ts[0]->pitch : 0,
                             c.flat_color[0], c.flat_color[1], c.flat_color[2], c.flat_color[3], c.reg(CTX::blend_control(0)), static_cast<unsigned long long>(c.ps->hash),
                             static_cast<unsigned long long>(c.vs->hash));
            };
            const auto exact_depth = [&] {
                for (size_t m = n + 1; m < commands.size(); ++m) {
                    const auto &next = commands.note(m);
                    if (!next.draws() || next.flat || (next.depth & 0xfff) != zt->base) continue;
                    return ((next.surface >> 16) & 3) && ((next.depth >> 16) & 1);
                }
                return std::ranges::any_of(targets, [&](const auto &e) {
                    const target &t = e.second;
                    return t.depth && t.drawn && t.depth_format && t.samples != VK_SAMPLE_COUNT_1_BIT && t.base == zt->base;
                });
            };
            // Counted by an occlusion query, a clear still need not be drawn: every sample of its rectangle passes, a number known here.
            // XBOX360_COUNTED_FILLS=0: drawn. 2 (a test's, not with XBOX360_ZPD_ON_GPU=1): drawn, the query's result held against the number.
            static const char counted_fills = test_env("XBOX360_COUNTED_FILLS") ? test_env("XBOX360_COUNTED_FILLS")[0] : '1';
            const u32 fill_samples = !c.count ? 0u
                                              : static_cast<u32>(std::max(std::min(covered.x1, static_cast<i32>(zt->width)) - covered.x0, 0)) *
                                                    static_cast<u32>(std::max(std::min(covered.y1, static_cast<i32>(zt->height)) - covered.y0, 0)) * static_cast<u32>(zt->samples);
            const bool countable = !c.count || (counted_fills == '1' && c.cover_exact);
            const auto count_fill = [&] {
                if (!c.count) return;
                if (slot.samples && fill_samples) slot.zpd.push_back({true, ~0u, 0, 0, fill_samples});
                ++fills_counted;
            };
            // XBOX360_DEPTH_FILLS=0 (a test's): a clear of the depth alone drawn.
            static const bool depth_fills_on = !(test_env("XBOX360_DEPTH_FILLS") && test_env("XBOX360_DEPTH_FILLS")[0] == '0');
            const auto half_fill = [&] { // the depth and stencil a flat one leaves
                edram_fill f;
                f.depth = true, f.z = c.flat_z;
                f.stencil = z_op == 2 ? c.reg(CTX::RB_STENCILREFMASK) & 0xff : 0;
                const u32 d = zt->depth_format ? float_to_20e4(c.flat_z) : static_cast<u32>(std::nearbyint(static_cast<double>(c.flat_z) * 16777215.0));
                f.raw[0] = f.raw[1] = d << 8 | f.stencil;
                return f;
            };
            samples_known = counted_fills == '2' && c.cover_exact && fills_on && every_pixel && ((c.flat && z_fills) || (!c.cover_transformed && stencils && !writes_z)) ? fill_samples : 0;
            samples_kind = (zt->msaa & 3) | (covered.x0 > c.cover_x0 || covered.y0 > c.cover_y0 || covered.x1 < c.cover_x1 || covered.y1 < c.cover_y1 ? 4u : 0u);
            if (fills_on && c.flat && every_pixel && countable && !c.dump && covered.x1 > covered.x0 && covered.y1 > covered.y0 &&
                (z_fills ? !exact_depth() : !(writes_z || stencils))) {
                bool fill = !z_fills || whole_tiles(*zt, covered);
                std::array<edram_fill, 4> colours;
                u32 written = 0;
                for (u32 i = 0; i < 4 && fill; ++i) {
                    const u32 mask = (c.reg(CTX::RB_COLOR_MASK) >> (4 * i)) & 0xf;
                    if (!ts[i] || !mask || mode != 4) continue;
                    const float scale = std::ldexp(1.0f, static_cast<i32>(c.reg(CTX::color_info(i)) << 6) >> 26);
                    std::array<float, 4> v = c.flat_color;
                    for (float &x : v) x *= scale;
                    fill = !i && mask == 0xf && (c.reg(CTX::blend_control(i)) & 0x1fff1fff) == 0x00010001 && (c.flat & X::render_command::FLAT_COLOR) &&
                           whole_tiles(*ts[i], covered) && colour_fill(ts[i]->format, v, colours[i]);
                    written |= 1u << i;
                }
                if (fill) {
                    for (u32 i = 0; i < 4; ++i)
                        if ((written >> i) & 1) fill_tiles(*ts[i], covered, colours[i]);
                    if (z_fills) fill_tiles(*zt, covered, half_fill());
                    ++flat_draws;
                    count_fill();
                    continue;
                }
                drawn("part of a tile, or a target's state");
            } else if (fills_on && every_pixel && !c.cover_transformed && countable && !c.dump && covered.x1 > covered.x0 && covered.y1 > covered.y0 && stencils && !writes_z && (z_op == 1 || z_op == 2) &&
                       ((c.reg(CTX::RB_STENCILREFMASK) >> 16) & 0xff) == 0xff && (mode == 5 || !(c.reg(CTX::RB_COLOR_MASK) & 0xffff)) &&
                       fill_half(cb, *zt, covered, VK_IMAGE_ASPECT_STENCIL_BIT, half_fill(), end_pass)) {
                // The stencil alone cleared (between a scene's lights, through that same 4x view: the whole depth had been carried
                // over sample by sample, and back into the scene's target after. Red Dead Redemption's town: 5 ms of a picture.)
                count_fill();
                continue;
            } else if (fills_on && every_pixel && countable && !c.dump && covered.x1 > covered.x0 && covered.y1 > covered.y0 && writes_z && !stencils && (c.flat & X::render_command::FLAT_DEPTH) &&
                       (mode == 5 || !(c.reg(CTX::RB_COLOR_MASK) & 0xffff)) && depth_fills_on && !exact_depth() &&
                       fill_half(cb, *zt, covered, VK_IMAGE_ASPECT_DEPTH_BIT, half_fill(), end_pass)) {
                // The depth alone, the stencil under it left (Saints Row: Gat out of Hell and IV, each of their shadow maps: a 1040x1040
                // one carried over into the 4x view of half its size and back).
                count_fill();
                continue;
            } else drawn("not a clear");
            // A draw that writes no colour to a target (a Z pass) leaves that target's tiles to
            // whoever wrote them last: it may share EDRAM with the depth.
            for (u32 i = 0; i < 4; ++i)
                if (ts[i] && ((c.reg(CTX::RB_COLOR_MASK) >> (4 * i)) & 0xf)) {
                    sync_cause = 5;
                    const bool whole = mode == 4 && ((c.reg(CTX::RB_COLOR_MASK) >> (4 * i)) & 0xf) == 0xf && (c.reg(CTX::blend_control(i)) & 0x1fff1fff) == 0x00010001;
                    edram_sync(cb, *ts[i], rx0, ry0, rx1, ry1, end_pass, whole ? covered : pixel_rect{});
                }
            // So with one that neither tests depth nor stencil (it neither reads nor writes them).
            sync_cause = 6;
            sync_command = &c;
            // (Depth and stencil share their tiles' words: both written, the stencil zeroed or replaced under a whole mask.)
            const u32 zpass = (dc >> 14) & 7;
            const bool depth_whole = (dc & 7) == 7 && (zpass == 1 || zpass == 2) && ((c.reg(CTX::RB_STENCILREFMASK) >> 16) & 0xff) == 0xff;
            if (dc & 3) edram_sync(cb, *zt, rx0, ry0, rx1, ry1, end_pass, depth_whole ? covered : pixel_rect{});
            sync_command = nullptr;
            if (c.dump) {
                // XBOX360_TARGET_DUMP_MRT=k: its k-th colour target instead of the first (a G-buffer's others).
                static const u32 dump_mrt = test_env("XBOX360_TARGET_DUMP_MRT") ? std::atoi(test_env("XBOX360_TARGET_DUMP_MRT")) & 3 : 0;
                dump_targets(cb, slot, c.dump - 1, ts[dump_mrt], zt, end_pass);
                dump_recorded = true;
                if (test_env("XBOX360_SYNC_AFTER_DUMP"))
                    std::fprintf(stderr, "[edram sync] -- draw d%u recorded (depth base %u pitch %u msaa %u)\n", c.dump - 1, zt ? zt->base : 0,
                                 zt ? zt->pitch : 0, zt ? zt->msaa : 0);
            }
        }
        // A draw writing no colour to a target needs it not bound: it stays in the pass open where
        // its depth target and the colour targets it writes are that pass's, and the pass covers it
        // (a light's stencil mark between its draws into two targets; shadow depth between colour
        // targets it does not write).
        const formats own_formats = formats_of(ts);
        // Its viewport, scissor and window transform are its own targets' size either way (so it
        // rasterises as in a pass of its own).
        bool stays = current && current_zt == zt;
        VkExtent2D own{zt->width, zt->height};
        for (u32 i = 0; i < 4; ++i)
            if (ts[i]) {
                own = {std::min(own.width, ts[i]->width), std::min(own.height, ts[i]->height)};
                if ((c.reg(CTX::RB_COLOR_MASK) >> (4 * i)) & 0xf) stays &= current_ts[i] == ts[i];
            }
        stays &= current_extent.width >= own.width && current_extent.height >= own.height;
        if (stays && ts != current_ts) {
            static long stay_log = test_env("XBOX360_PASS_LOG") ? std::atol(test_env("XBOX360_PASS_LOG")) : 0;
            if (stay_log > 0) {
                --stay_log;
                std::fprintf(stderr, "[xenos pass] stays command %zu:", n);
                for (u32 i = 0; i < 4; ++i)
                    if (ts[i] != current_ts[i])
                        std::fprintf(stderr, " c%u %d/%d -> pass %d/%d", i, ts[i] ? static_cast<int>(ts[i]->base) : -1, ts[i] ? static_cast<int>(ts[i]->pitch) : -1,
                                     current_ts[i] ? static_cast<int>(current_ts[i]->base) : -1, current_ts[i] ? static_cast<int>(current_ts[i]->pitch) : -1);
                std::fprintf(stderr, "; colour mask %08x targets %x depth %08x\n", c.reg(CTX::RB_COLOR_MASK), c.color_targets(), c.reg(CTX::RB_DEPTHCONTROL));
            }
        }
        VkExtent2D extent = own;
        VkFramebuffer fb = current;
        if (!stays) {
            fb = framebuffer_for(ts, *zt, extent, error);
            if (!fb) return fail("xenos renderer: a framebuffer");
        }
        if (current != fb) {
            // XBOX360_PASS_LOG=n: the first n passes begun, each's targets (by EDRAM base, pitch,
            // MSAA mode and format), and whether the one before ended for them.
            static long pass_log = test_env("XBOX360_PASS_LOG") ? std::atol(test_env("XBOX360_PASS_LOG")) : 0;
            if (pass_log > 0) {
                --pass_log;
                std::fprintf(stderr, "[xenos pass] %s command %zu:", current ? "after other targets" : "new", n);
                for (u32 i = 0; i < 4; ++i)
                    if (ts[i]) std::fprintf(stderr, " c%u %u/%u/%u/%u", i, ts[i]->base, ts[i]->pitch, ts[i]->msaa, ts[i]->format);
                std::fprintf(stderr, " z %u/%u/%u; colour mask %08x depth %08x\n", zt->base, zt->pitch, zt->msaa, c.reg(CTX::RB_COLOR_MASK),
                             c.reg(CTX::RB_DEPTHCONTROL));
            }
            if (current) {
                vkCmdEndRenderPass(cb);
                phase(PHASE_OTHER);
                ++times.pass_ends[3];
            }
            VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
            rbi.renderPass = pass_for(formats_of(ts), t->msaa);
            rbi.framebuffer = fb;
            {
                // Its render area: from the origin to the farthest corner of the scissors of the
                // draws that may share it (those after it to the next command that is not a draw, a
                // texture decode or other depth): a tiled GPU loads and stores the attachments over
                // that alone (MoltenVK sizes Metal's render target to it). The shadow targets are
                // 8192 rows tall, and their passes had loaded and stored every row (~1,700 of ~3,900
                // passes a second at BioShock Infinite's title screen).
                i32 ax = 0, ay = 0;
                for (size_t m = n; m < commands.size(); ++m) {
                    const auto &d = commands.note(m);
                    if (!d.draws() || (m > n && !decodes[m].empty()) || d.depth != note.depth || d.surface != note.surface) break;
                    const u32 dtl = d.scissor_tl, dbr = d.scissor_br, doff = d.offset;
                    const i32 dx = (dtl >> 31) ? 0 : signed15(doff), dy = (dtl >> 31) ? 0 : signed15(doff >> 16);
                    const bool use = extent_use() & 4;
                    ax = std::max(ax, std::min(static_cast<i32>(dbr & 0x7fff) + dx, d.extent_x1 && use ? static_cast<i32>(d.extent_x1) : 1 << 30));
                    ay = std::max(ay, std::min(static_cast<i32>((dbr >> 16) & 0x7fff) + dy, d.extent_y1 && use ? static_cast<i32>(d.extent_y1) : 1 << 30));
                }
                // XBOX360_TALL_LOG=n: the first n passes over targets 4096 rows or more, with what
                // bounds their draws (window and screen scissors, viewport, VTE and clipping).
                static long tall_log = test_env("XBOX360_TALL_LOG") ? std::atol(test_env("XBOX360_TALL_LOG")) : 0;
                if (tall_log > 0 && extent.height >= 4096) {
                    --tall_log;
                    const auto f = [&](u32 r) { return std::bit_cast<float>(c.reg(r)); };
                    std::fprintf(stderr, "[xenos tall] %ux%u area to (%d,%d): window %08x-%08x offset %08x screen %08x-%08x vport x %g+%g y %g+%g vte %08x clip %08x count %u\n",
                                 extent.width, extent.height, ax, ay, c.reg(CTX::PA_SC_WINDOW_SCISSOR_TL), c.reg(CTX::PA_SC_WINDOW_SCISSOR_BR),
                                 c.reg(CTX::PA_SC_WINDOW_OFFSET), c.reg(CTX::PA_SC_SCREEN_SCISSOR_TL), c.reg(CTX::PA_SC_SCREEN_SCISSOR_TL + 1), f(CTX::PA_CL_VPORT_XSCALE), f(CTX::PA_CL_VPORT_XSCALE + 1),
                                 f(CTX::PA_CL_VPORT_XSCALE + 2), f(CTX::PA_CL_VPORT_XSCALE + 3), c.reg(CTX::PA_CL_VTE_CNTL), c.reg(CTX::PA_CL_CLIP_CNTL),
                                 c.initiator >> 16);
                }
                static const bool whole = test_env("XBOX360_WHOLE_PASSES") != nullptr;
                const u32 aw = whole ? extent.width : static_cast<u32>(std::clamp(ax, 1, static_cast<i32>(extent.width)));
                const u32 ah = whole ? extent.height : static_cast<u32>(std::clamp(ay, 1, static_cast<i32>(extent.height)));
                rbi.renderArea = {{0, 0}, {aw, ah}};
            }
            if (phase_pool) {
                u32 formats = (zt->img.format & 0xffu) << 24;
                for (u32 i = 0; i < 3; ++i)
                    if (ts[i]) formats |= (ts[i]->img.format & 0xffu) << (8 * i);
                phase(phase_note{PHASE_PASS, static_cast<u8>(t->samples), static_cast<u16>(extent.width), static_cast<u16>(extent.height), 0, formats});
            }
            vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
            {
                const target *all[5] = {ts[0], ts[1], ts[2], ts[3], zt};
                census_pass(2, rbi.renderArea.extent, all, 5);
            }
            ++recording_makeup[2];
            current = fb;
            current_ts = ts;
            current_zt = zt;
            current_extent = extent;
            current_formats = own_formats;
        }
        bool kills_here = interp_kills;
        VkPipeline p = own_pipeline;
        // The first draw after its depth came back from EDRAM's words (edram_sync, just above): its rounding pipeline where that
        // one is at hand; else this once as it is.
        if (!rounds && !interpreted && depth_rounds(c, zt)) {
            pipeline_async = true;
            const bool open = open_given, mixed = mixed_given, whole = whole_given;
            const recipe state = open ? open_state : recipe{};
            if (const VkPipeline q = pipeline(c, interpolators, param_gen, error, nullptr, true)) p = own_pipeline = q, rounds = true;
            else if (open) open_given = true, mixed_given = mixed, whole_given = whole, open_state = state;
            pipeline_async = false;
        } else if (!rounds && interpreted && depth_rounds(c, zt)) {
            bool waiting = false;
            if (const VkPipeline q = interp_pipeline(c, kills_here, error, nullptr, INTERP_BUILT_AHEAD && interp_mode != 2 ? &waiting : nullptr, true)) p = own_pipeline = q, rounds = true;
        }
        rounded_draws += rounds;
        if (const u32 dc = c.reg(CTX::RB_DEPTHCONTROL), test = (dc >> 4) & 7; zt && zt->words() && (dc & 2) && !c.flat) {
            if (test == 2 || test == 5) zt->words_equal_at = batch_number;
            if ((dc & 4) && !rounds) zt->unrounded_at = ++words_clock;
        }
        if (current_formats != own_formats) {
            bool waiting = false;
            if (interpreted) {
                p = interp_pipeline(c, kills_here, error, &current_formats, INTERP_BUILT_AHEAD && interp_mode != 2 ? &waiting : nullptr, rounds);
            } else {
                // For the pass's formats: built by the pack's threads as the draw's own is, the draw left out till
                // then. Built here, the draw waiting, the original Deus Ex's lab once stood 8.5 s on one, and the
                // game, its GPU still, wrote to a register of the GPU's not modelled (+0x3200) and stopped.
                pipeline_async = true;
                p = pipeline(c, interpolators, param_gen, error, &current_formats, rounds);
                pipeline_async = false;
                waiting = pipeline_not_ready;
                // (One that waited for its own halves, above, waits for this pass's too: not left out.)
                if (!p && waiting && waited_linked) p = linked_waited(c, interpolators, param_gen, &current_formats, rounds);
                // The interpreter draws it meanwhile, here too. (It stood its second for this, and was left out all the same.)
                if (!p && waiting && !waited_linked && interp_mode && !leaving_out &&
                    interp_program(*c.vs, interp_steps_of[0], interp_steps_of[1], interp_weights[0], c.loops.data()) &&
                    interp_program(*c.ps, interp_steps_of[2], interp_steps_of[3], interp_weights[1], c.loops.data())) {
                    bool state_waits = false;
                    p = interp_pipeline(c, kills_here, error, &current_formats, INTERP_BUILT_AHEAD ? &state_waits : nullptr, rounds);
                    if (p) {
                        interpreted = true, open_given = mixed_given = whole_given = false;
                        const u64 cost = interp_estimate(c, !pixels_idle(interp_state, c));
                        ++interp_draws, ++job_now.interpreted, job_now.cost += cost, interp_cost += cost, interp_cost_all += cost;
                    }
                }
                if (!p && waiting && left_wait_ms && !leaving_out) p = pipeline_waited(c, interpolators, param_gen, &current_formats, left_wait_ms, rounds);
            }
            if (!p && waiting) {
                ++draws_left_out;
                ++job_now.left_out;
                if (c.count && slot.samples) slot.zpd.push_back({true, ~0u, 0, 0, 1000});
                if (left_out_lines < 200) {
                    ++left_out_lines;
                    char stamp[16];
                    wall_stamp(stamp);
                    std::fprintf(stderr, "[xenos] %s a draw left out: its pipeline for a pass of other targets is being built (%llu left out so far)\n",
                                 stamp, static_cast<unsigned long long>(draws_left_out));
                }
                continue;
            }
        }
        if (!p) return fail("xenos renderer: a draw's pipeline in a pass of other targets");
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
        if (open_given && !interpreted) set_state(cb, open_state, !whole_given && vk->dynamic_samples);
        if (interpreted) {
            if (interp_dynamic) set_state(cb, interp_state, false);
            // The interpreter's layout: the draw's two sets, the steps (set 2).
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, interp_layout, 0, 2, sets, 1, &constants_offset);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, interp_layout, 2, 1, &interp_set, 0, nullptr);
        } else if (open_given) {
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, whole_given && !general_mixed ? layout : open_layout(), 0, 2, sets, 1, &constants_offset);
            if (mixed_given) vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, interp_layout, 2, 1, &interp_set, 0, nullptr);
        } else {
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 2, sets, 1, &constants_offset);
        }
        if (phase_now.kind == PHASE_PASS) ++phase_now.count;
        // The window transform's inputs (xenos.vert's main).
        const u32 offset = c.reg(CTX::PA_SC_WINDOW_OFFSET);
        const float wx = static_cast<float>(signed15(offset)), wy = static_cast<float>(signed15(offset >> 16));
        push_block push{};
        // The window transform's frame (xenos_vertex_main.glsl: a window position over it to clip space, the viewport
        // back): one size for every draw, not the framebuffer's extent. The extent is the least of the pass's targets,
        // and a target is as tall as the tallest draw it has had: a depth-only pass over a target made taller by an
        // earlier scene and the pass that draws again over it with its 704-row colour targets had different frames,
        // and the same vertex came out a hair apart in each, its depth too: Far Cry 3's terrain, drawn in its depth
        // pre-pass and again with GEQUAL, lost half its pixels in hatching and whole patches, which the deferred
        // pass lit as white (its cage scene, live only: a replay's targets were all one height). A power of two (the
        // division exact) at least as large as any target (16,384 rows at most), as large as the device allows.
        static const float frame = [&] {
            const u32 most = std::min(vk->props.limits.maxViewportDimensions[0], vk->props.limits.maxViewportDimensions[1]);
            u32 f = 1;
            while (f * 2 <= most && f < 16384) f *= 2;
            return static_cast<float>(f);
        }();
        const float frame_w = std::max(frame, static_cast<float>(extent.width)), frame_h = std::max(frame, static_cast<float>(extent.height));
        push.target[0] = frame_w;
        push.target[1] = frame_h;
        push.target[2] = wx;
        push.target[3] = wy;
        for (u32 i = 0; i < 3; ++i) {
            push.scale[i] = std::bit_cast<float>(c.reg(CTX::PA_CL_VPORT_XSCALE + 2 * i));
            push.offset[i] = std::bit_cast<float>(c.reg(CTX::PA_CL_VPORT_XSCALE + 2 * i + 1));
        }
        push.control[0] = c.reg(CTX::PA_CL_VTE_CNTL);
        // The polygon offset: PA_SU_SC_MODE_CNTL bit 11 the front faces', bit 12 the back's, bit 13 points' and lines'
        // (the front's values), each a scale of the depth's steepest slope (in sixteenths: Direct3D's 1.0 is written 16)
        // and an offset in depth itself. The slope's is Vulkan's; its constant factor is in units of the depth format
        // (a float's, by the primitive's own depth), so the offset goes into the window transform's, exact. Games draw
        // their shadow maps with both: without them every sunlit surface shadowed itself in a fine hatching (Red Dead
        // Redemption's Armadillo). XBOX360_POLY_OFFSET=0: none, as before 2026-12-16.
        {
            const u32 dc_here = c.reg(CTX::RB_DEPTHCONTROL);
            static const bool offsets = !test_env("XBOX360_POLY_OFFSET") || test_env("XBOX360_POLY_OFFSET")[0] != '0';
            const u32 su = c.reg(CTX::PA_SU_SC_MODE_CNTL), prim = c.initiator & 0x3f;
            const bool polygons = prim >= 4 && prim != 8;
            const bool front = polygons && (su >> 11 & 1) && !(su & 1), behind = polygons && (su >> 12 & 1) && !(su & 2);
            const auto value = [&](u32 n) { return std::bit_cast<float>(c.reg(CTX::PA_SU_POLY_OFFSET_FRONT_SCALE + n)); };
            float slope = 0.0f, constant = 0.0f;
            if (offsets && (front || (!polygons && (su >> 13 & 1)))) slope = value(0), constant = value(1);
            else if (offsets && behind) slope = value(2), constant = value(3);
            // One of the two faces drawn offset, or each its own: the front's for both.
            if (offsets && polygons && !(su & 3) && (front != behind || (front && (value(0) != value(2) || value(1) != value(3)))))
                report_unmodelled("xenos renderer", "a polygon offset not the same for the front and back faces drawn: one for both");
            if (constant != 0.0f) {
                push.offset[2] = ((push.control[0] & 0x20) ? push.offset[2] : 0.0f) + constant;
                push.control[0] |= 0x20;
            }
            // A nearer (or farther) test against depths that came back from EDRAM's words, the draw's own not rounded as those are
            // (depth_rounds: that would take its tests early away): half a step of theirs, so that a surface meets itself as on the
            // chip, there or not there whole; not for one that writes, which would leave its depth moved. In units of a float's last
            // place at the primitive's depth: a step of the 20e4 format's is eight; of 24-bit unsigned normalised depth's a fixed 2^-24.
            float half_step = 0.0f;
            if (zt->words() && !rounds && (dc_here & 2) && !(dc_here & 4) && zt->samples == VK_SAMPLE_COUNT_1_BIT) {
                const u32 test = (dc_here >> 4) & 7;
                const float way = test == 1 || test == 6 ? 1.0f : test == 3 || test == 4 ? -1.0f : 0.0f;
                if (zt->depth_format) half_step = 4.0f * way;
                else if (way != 0.0f) push.offset[2] = ((push.control[0] & 0x20) ? push.offset[2] : 0.0f) + way * 0x1p-25f, push.control[0] |= 0x20;
            }
            vkCmdSetDepthBias(cb, half_step, 0.0f, slope / 16.0f);
        }
        // Bit 2: PA_CL_CLIP_CNTL's CLIP_DISABLE (bit 16) on a device without depth clamp: the vertex's
        // depth clamped in the shader instead (exact for flat primitives; the pipeline's clamp else).
        // Bits 8-12: PA_SU_VTX_CNTL's ROUND_MODE (8-9) and QUANT_MODE (10-12), the grid its vertices snap to.
        push.control[1] = ((c.reg(CTX::PA_SU_VTX_CNTL) & 1) ? 0u : 1u) | ((c.reg(CTX::PA_SU_SC_MODE_CNTL) >> 16 & 1) ? 2u : 0u) |
                          ((c.reg(CTX::PA_CL_CLIP_CNTL) >> 16 & 1) && !vk->depth_clamp ? 4u : 0u) | (c.reg(CTX::PA_SU_VTX_CNTL) >> 1 & 0x1fu) << 8;
        const bool rectangles = (c.initiator & 0x3f) == 8;
        push.control[2] = rectangles ? 1u : 0u;
        push.control[3] = c.reg(CTX::VGT_INDX_OFFSET);
        if (interpreted) {
            interp_push_block ip{};
            ip.draw = push;
            for (u32 i = 0; i < 4; ++i) ip.program[i] = interp_steps_of[i];
            if (pixels_idle(interp_state, c)) ip.program[3] = 0, ++interp_idle;
            // (No input past the registers the program has of its own.)
            const xenos_interpreter::shape &vs = interp_programs[c.vs->hash].shape, &ps = interp_programs[c.ps->hash].shape;
            ip.inputs[0] = std::min(interpolators, ps.registers);
            ip.inputs[1] = param_gen < ps.registers ? param_gen : 64;
            ip.inputs[2] = (kills_here ? 1u : 0u) | vs.exports << 8;
            ip.inputs[3] = ps.first;
            vkCmdPushConstants(cb, interp_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof ip, &ip);
        } else if (open_given && !(whole_given && !general_mixed) && interp_layout) {
            interp_push_block ip{};
            ip.draw = push;
            u32 weight;
            if (mixed_given && interp_program(*c.vs, ip.program[0], ip.program[1], weight)) ip.inputs[2] = interp_programs[c.vs->hash].shape.exports << 8;
            vkCmdPushConstants(cb, interp_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof ip, &ip);
        } else {
            vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof push, &push);
        }
        // RB_STENCILREFMASK: the reference 0-7, the compare mask 8-15, the write mask 16-23; the back
        // faces' own (RB_STENCILREFMASK_BF) where RB_DEPTHCONTROL bit 7 gives them their own stencil.
        const u32 stencil = c.reg(CTX::RB_STENCILREFMASK);
        const u32 back = (c.reg(CTX::RB_DEPTHCONTROL) & 0x80) ? c.reg(CTX::RB_STENCILREFMASK_BF) : stencil;
        vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_BIT, stencil & 0xff);
        {
            // The constant blend colour, RB_BLEND_RED-ALPHA (0x2105-0x2108, floats), for the constant factors.
            float constants[4];
            for (u32 i = 0; i < 4; ++i) constants[i] = std::bit_cast<float>(c.reg(CTX::RB_BLEND_RED + i));
            vkCmdSetBlendConstants(cb, constants);
        }
        vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_BIT, (stencil >> 8) & 0xff);
        vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_BIT, (stencil >> 16) & 0xff);
        vkCmdSetStencilReference(cb, VK_STENCIL_FACE_BACK_BIT, back & 0xff);
        vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_BACK_BIT, (back >> 8) & 0xff);
        vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_BACK_BIT, (back >> 16) & 0xff);
        // Over the window transform's frame (push.target), as the vertex shader maps positions over it.
        const VkViewport viewport{0.0f, 0.0f, frame_w, frame_h, 0.0f, 1.0f};
        vkCmdSetViewport(cb, 0, 1, &viewport);
        // The window scissor, moved by the window offset unless its bit 31 says not.
        const u32 tl = c.reg(CTX::PA_SC_WINDOW_SCISSOR_TL), br = c.reg(CTX::PA_SC_WINDOW_SCISSOR_BR);
        i32 x0 = static_cast<i32>(tl & 0x7fff), y0 = static_cast<i32>((tl >> 16) & 0x7fff);
        i32 x1 = static_cast<i32>(br & 0x7fff), y1 = static_cast<i32>((br >> 16) & 0x7fff);
        if (!(tl >> 31)) {
            x0 += static_cast<i32>(wx);
            x1 += static_cast<i32>(wx);
            y0 += static_cast<i32>(wy);
            y1 += static_cast<i32>(wy);
        }
        if (c.extent_x1 && (extent_use() & 8)) x1 = std::min(x1, static_cast<i32>(c.extent_x1)), y1 = std::min(y1, static_cast<i32>(c.extent_y1));
        x0 = std::clamp(x0, 0, static_cast<i32>(extent.width));
        x1 = std::clamp(x1, x0, static_cast<i32>(extent.width));
        y0 = std::clamp(y0, 0, static_cast<i32>(extent.height));
        y1 = std::clamp(y1, y0, static_cast<i32>(extent.height));
        const VkRect2D scissor{{x0, y0}, {static_cast<u32>(x1 - x0), static_cast<u32>(y1 - y0)}};
        vkCmdSetScissor(cb, 0, 1, &scissor);
        const u32 count = c.initiator >> 16;
        // Inside an occlusion query (render_command::count): its samples that pass the depth and
        // stencil tests counted (settle_samples), the query ended once it is drawn.
        struct query_end {
            VkCommandBuffer cb;
            VkQueryPool pool;
            u32 index;
            bool on;
            ~query_end() {
                if (on) vkCmdEndQuery(cb, pool, index);
            }
        } counting{cb, slot.samples, next_query, false};
        if (c.count && slot.samples) {
            static long each_draw = test_env("XBOX360_ZPD_EACH") ? std::atol(test_env("XBOX360_ZPD_EACH")) : 0;
            if (each_draw > 0) {
                --each_draw;
                std::fprintf(stderr, "[xenos zpd each] draw for query %u: prim %u count %u, scissor %d,%d %ux%u, pass %ux%u msaa %u, depth %08x\n", next_query,
                             c.initiator & 0x3f, c.initiator >> 16, scissor.offset.x, scissor.offset.y, scissor.extent.width, scissor.extent.height,
                             extent.width, extent.height, zt ? zt->msaa : 9, c.reg(CTX::RB_DEPTHCONTROL));
            }
            if (next_query < slot.samples_capacity) {
                vkCmdBeginQuery(cb, slot.samples, next_query, vk->occlusion_precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
                slot.zpd.push_back({false, next_query, 0, samples_kind, samples_known});
                counting.on = true;
                ++next_query;
            } else {
                slot.zpd.push_back({true, ~0u, 0, 0, 1000}); // past the pool: 1,000 more (visible)
            }
        }
        // A quad list (13, Xenia's kQuadList) is drawn as two triangles a quad, 0 1 2 and 0 2 3, by
        // indices made here (the capture took whole quads only).
        const bool quads = (c.initiator & 0x3f) == 13;
        const auto quad_indices = [&](const u32 *from, u32 n) -> bool {
            static constexpr u32 corner[6] = {0, 1, 2, 0, 2, 3};
            if (!from) { // their vertices in order: the same for every such draw, kept
                if (n / 4 > quads_in_order_count) {
                    if (quads_in_order.handle) made.buffers.push_back(std::exchange(quads_in_order, {}));
                    const u32 quads_made = std::bit_ceil(std::max<u32>(n / 4, 4096));
                    quads_in_order_count = 0;
                    if (!make_buffer(VkDeviceSize{quads_made} * 6 * 4, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, quads_in_order)) return false;
                    auto *to = static_cast<u32 *>(quads_in_order.mapped);
                    for (u32 q = 0; q < quads_made; ++q)
                        for (u32 k = 0; k < 6; ++k) to[6 * q + k] = 4 * q + corner[k];
                    vmaFlushAllocation(vk->allocator, quads_in_order.allocation, 0, VK_WHOLE_SIZE);
                    quads_in_order_count = quads_made;
                }
                vkCmdBindIndexBuffer(cb, quads_in_order.handle, 0, VK_INDEX_TYPE_UINT32);
                vkCmdDrawIndexed(cb, n / 4 * 6, 1, 0, 0, 0);
                return true;
            }
            buffer expanded;
            if (!make_buffer(VkDeviceSize{n / 4 * 6} * 4, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, expanded)) return false;
            made.buffers.push_back(expanded);
            auto *to = static_cast<u32 *>(expanded.mapped);
            for (u32 q = 0; q < n / 4; ++q)
                for (u32 k = 0; k < 6; ++k) to[6 * q + k] = from[4 * q + corner[k]];
            vmaFlushAllocation(vk->allocator, expanded.allocation, 0, VK_WHOLE_SIZE);
            vkCmdBindIndexBuffer(cb, expanded.handle, 0, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cb, n / 4 * 6, 1, 0, 0, 0);
            return true;
        };
        // Kept indices (index_key): their buffer (made above, from the command that brought their bytes) bound.
        const kept_buffer *const kept_indices = c.index_key ? kept_index_buffers.find(c.index_key) : nullptr;
        if (kept_indices) {
            ++index_binds;
            vkCmdBindIndexBuffer(cb, kept_indices->b.handle, 0, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cb, count, 1, 0, 0, 0);
        } else if (c.index_key && c.indices < 0) {
            // The command processor counts them held and this cache lacks them: never expected. Not drawn.
            if (index_missing++ < 8)
                std::fprintf(stderr, "xenos renderer: a draw named kept index buffer %016llx, which the renderer lacks: not drawn\n",
                             static_cast<unsigned long long>(c.index_key));
        } else if (c.indices >= 0) {
            buffer indices;
            if (!make_buffer(VkDeviceSize{count} * 4, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, indices))
                return fail("xenos renderer: a draw's index buffer could not be made");
            made.buffers.push_back(indices);
            auto *out = static_cast<u32 *>(indices.mapped);
            converted_indices(c, out);
            if (quads) {
                if (!quad_indices(out, count)) return fail("xenos renderer: a quad list's index buffer could not be made");
                continue;
            }
            vmaFlushAllocation(vk->allocator, indices.allocation, 0, VK_WHOLE_SIZE);
            vkCmdBindIndexBuffer(cb, indices.handle, 0, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cb, count, 1, 0, 0, 0);
        } else if (quads) {
            if (!quad_indices(nullptr, count)) return fail("xenos renderer: a quad list's index buffer could not be made");
        } else {
            // Generated indices: VGT_INDX_OFFSET and up (xenos.vert adds it); a rectangle's three
            // vertices drawn as six.
            vkCmdDraw(cb, rectangles ? count / 3 * 6 : count, 1, 0, 0);
        }
    }
    const auto tr3 = job_times::clock::now();
    if (current) {
        vkCmdEndRenderPass(cb);
        phase(PHASE_OTHER);
        ++times.pass_ends[4];
    }
    writes_before(~size_t{0});
    // (A texture the last command's resolve was to write itself and did not.)
    if (!decodes[commands.size()].empty()) {
        phase(PHASE_DECODE);
        if (!decode_textures(decodes[commands.size()])) return fail("xenos renderer: a pending texture's decode");
        phase(PHASE_OTHER);
    }
    // A readback's copy reads its copy's bytes: put-off encodes into it (a kept resolve after it in the batch) first. And
    // those asked for (kind::encode).
    for (auto &[base, m] : memories)
        if (!m.pending.empty() &&
            (std::any_of(readback_copies.begin(), readback_copies.end(), [&](const readback_copy &rc) { return rc.from == m.bytes.handle; }) ||
             std::any_of(encodes_wanted.begin(), encodes_wanted.end(), [&](const auto &r) { return r.first < u64{base} + m.size && r.second > base; })) &&
            !flush_encodes(cb, slot.pool, made, m, true))
            return fail("xenos renderer: a put-off encode before a readback");
    if (!readback_copies.empty()) {
        phase(PHASE_READBACK);
        memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        for (const auto &copy : readback_copies) vkCmdCopyBuffer(cb, copy.from, copy.to, 1, &copy.region);
        phase(PHASE_OTHER);
    }
    // The batch's occlusion query blocks, written by the GPU after its draws, as the Xenos writes
    // them (shaders/xenos_zpd.comp): the counted draws' results copied out, then one invocation
    // walking the batch's steps in the CP's order into guest RAM, the running count carried in
    // zpd_running from batch to batch. The guest sees them as the batch completes, with no readback
    // and no retirement between (settle_samples has nothing left).
    slot.zpd_on_gpu = false;
    // (The CP's words still to go into one of this batch's blocks, as the batch before retires: no change of the game's.)
    if (!counts_on_gpu && !later_writes.empty())
        for (auto &z : slot.zpd)
            for (const later_write &w : later_writes)
                if (z.write && z.query != ~0u && w.at >= z.at && w.at < z.at + 32) z.marks.emplace_back((w.at - z.at) >> 2, w.stored);
    static const char *const reuse = test_env("XBOX360_ZPD_REUSE"); // (xenos_zpd_reuse.h: a test's)
    if (reuse && !slot.zpd.empty() && memory && memory->ram) {
        if (!zpd_reuse) {
            char *end = nullptr;
            const u32 every = static_cast<u32>(std::strtoul(reuse, &end, 10));
            zpd_reuse = std::make_shared<zpd_reuse_test>(every, *end == ',' ? static_cast<u32>(std::strtoul(end + 1, nullptr, 10)) : 0u, ZPD_MARK);
        }
        for (auto &z : slot.zpd)
            if (z.write && z.query != ~0u && z.compare && u64{z.at} + 32 <= memory->ram_size) z.reused = zpd_reuse->queue(memory->ram + z.at, z.was);
    }
    // (Once on, every batch with steps: the running count is the GPU's alone.)
    if (counts_on_gpu && !slot.zpd.empty() && import_ram()) {
        u32 queries = 0, blocks = 0;
        for (const auto &s : slot.zpd) {
            if (!s.write) queries = std::max(queries, s.query + 1);
            else if (s.query != ~0u) ++blocks;
        }
        // Words still waiting to be written into one of this batch's blocks (write_after: the CP's
        // memory writes, made on the CPU as the batch before them retires) written now, before the
        // GPU writes the block: else one could land after it. Direct3D marks a query's end block
        // (its pass counts 0xFFFFFEED, by the GPU's own MEM_WRITE, then a WAIT_REG_MEM for the mark)
        // just before its EVENT_WRITE_ZPD; the GPU here wrote the counts as this batch ran, and
        // the retirement of the batch before, taken later, wrote the marks back over them: the
        // query read unfinished for ever (Mirror's Edge after its opening film, block 0x122A68C0,
        // thread 3 in Direct3D's GetData, 2026-12-11).
        if (!later_writes.empty() && blocks) {
            size_t kept = 0;
            for (size_t i = 0; i < later_writes.size(); ++i) {
                const later_write &w = later_writes[i];
                bool in_block = false;
                for (auto &s : slot.zpd)
                    if (s.write && s.query != ~0u && w.at >= s.at && w.at < s.at + 32) {
                        in_block = true;
                        s.was[(w.at - s.at) >> 2] = w.stored; // (its own mark, not the game's use of it)
                    }
                if (in_block) {
                    write_now(w.at, w.stored);
                    ++zpd_marks_early;
                } else {
                    later_writes[kept++] = w;
                }
            }
            later_writes.resize(kept);
        }
        {
            buffer steps, results;
            // The steps, then the words of the blocks to be compared, each two of a step's size.
            const auto compared = static_cast<size_t>(std::count_if(slot.zpd.begin(), slot.zpd.end(), [](const auto &s) { return s.compare && !s.earlier; }));
            if (!make_buffer(VkDeviceSize{16} * (slot.zpd.size() + 2 * compared), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, steps))
                return fail("xenos renderer: the query blocks' steps could not be made");
            made.buffers.push_back(steps);
            auto *st = static_cast<u32 *>(steps.mapped);
            u32 words_at = static_cast<u32>(slot.zpd.size());
            for (const auto &s : slot.zpd) {
                const u32 kind = !s.write ? 0u : s.query == ~0u ? 1u : 2u;
                st[0] = kind;
                st[1] = kind == 0 ? s.query : kind == 1 ? s.extra : s.at;
                st[2] = s.endian & 3;
                if (kind == 2 && s.compare && !s.earlier) {
                    std::memcpy(static_cast<u8 *>(steps.mapped) + size_t{16} * words_at, s.was.data(), 32);
                    st[2] |= words_at << 2; // (never 0: after the steps)
                    words_at += 2;
                }
                st[3] = s.extra;
                st += 4;
            }
            vmaFlushAllocation(vk->allocator, steps.allocation, 0, VK_WHOLE_SIZE);
            if (!make_buffer(VkDeviceSize{8} * (std::max<u32>(queries, 1) + std::max<u32>(blocks, 1)),
                             VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, results))
                return fail("xenos renderer: the query results' buffer could not be made");
            made.buffers.push_back(results);
            slot.zpd_results = results;
            slot.zpd_queries = queries;
            if (queries && !slot.samples) {
                // No pool (settle_samples's unreadable results): 1,000 samples each, visible.
                report_unmodelled("xenos renderer", "a batch's occlusion queries had no pool: its draws counted 1,000 samples each (visible)");
                auto *r = static_cast<u64 *>(results.mapped);
                for (u32 q = 0; q < queries; ++q) r[q] = 1000;
                vmaFlushAllocation(vk->allocator, results.allocation, 0, VK_WHOLE_SIZE);
            }
            if (queries && slot.samples) {
                vkCmdCopyQueryPoolResults(cb, slot.samples, 0, queries, results.handle, 0, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
                memory_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
            }
            VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            dai.descriptorPool = slot.pool;
            dai.descriptorSetCount = 1;
            dai.pSetLayouts = &zpd_set_layout;
            VkDescriptorSet set{};
            if (vkAllocateDescriptorSets(device, &dai, &set) != VK_SUCCESS) return fail("xenos renderer: the query blocks' descriptor set");
            const VkDescriptorBufferInfo infos[4] = {{steps.handle, 0, VK_WHOLE_SIZE},
                                                     {results.handle, 0, VK_WHOLE_SIZE},
                                                     {zpd_running.handle, 0, VK_WHOLE_SIZE},
                                                     {ram_import.buffer, 0, ram_import.size}};
            VkWriteDescriptorSet writes_of[4]{};
            for (u32 i = 0; i < 4; ++i)
                writes_of[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &infos[i], nullptr};
            vkUpdateDescriptorSets(device, 4, writes_of, 0, nullptr);
            const zpd_push push{static_cast<u32>(slot.zpd.size()), 0, static_cast<u32>(ram_import.size / 4), std::max<u32>(queries, 1)};
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, zpd_pipeline);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, zpd_layout, 0, 1, &set, 0, nullptr);
            vkCmdPushConstants(cb, zpd_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
            vkCmdDispatch(cb, 1, 1, 1);
            host_reads = true;
            slot.zpd_on_gpu = true;
        }
    }
    if (phase_pool) {
        // The last interval's, then the batch's end at the stamp after the phases'.
        phase_notes.push_back(phase_now);
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, static_cast<u32>(phase_notes.size()) + 1);
    } else if (queries && times.whole)
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, static_cast<u32>(commands.size()) + 1);
    if (host_reads && host_barriers)
        memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
    else if (host_reads)
        ++host_barriers_left;
    vkEndCommandBuffer(cb);
    {
        // The copies whose every resolve the command processor counted retired when it recorded
        // this batch: no later draw reads them (freed once this batch retires).
        std::erase_if(export_outputs, [&](export_output &o) {
            if (o.serial > retired_seen) return false;
            made.buffers.push_back(o.data);
            return true;
        });
        // (Kept on the GPU, a copy goes only at release_kept.)
        std::erase_if(memories, [&](auto &entry) {
            if (entry.second.kept || !entry.second.serial || entry.second.serial > retired_seen) return false;
            drop_encodes(made, entry.second);
            made.buffers.push_back(entry.second.bytes);
            return true;
        });
    }
    if (times.empty) {
        const auto e0 = job_times::clock::now();
        VkSubmitInfo none{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit_drain();
        VkResult r;
        {
            const std::lock_guard queue_held(queue_lock);
            r = vkQueueSubmit(vk->queue, 1, &none, slot.fence);
        }
        if (r == VK_SUCCESS) wait_fence(slot.fence);
        else vk->lost(r, "vkQueueSubmit");
        fences->let_go(slot.fence);
        vkResetFences(device, 1, &slot.fence);
        times.empty_ms += job_times::ms(e0, job_times::clock::now());
    }
    helpers_finish(); // the textures' texels, all in their staging buffers
    const auto t2 = job_times::clock::now();
    if (!submit(cb, slot.fence, error)) {
        release();
        for (auto &r : resolves) free_buffer(r.readback), free_buffer(r.stencil), free_buffer(r.encoded);
        return false;
    }
    const auto t3 = job_times::clock::now();
    // In flight: its resolves' destinations kept for its retirement.
    slot.used = true;
    slot.handed = handed;
    slot.number = ++submissions;
    next_slot = (next_slot + 1) % in_flight_most;
    for (auto &r : resolves) {
        auto &c = commands[r.command];
        readback b;
        b.data = r.readback;
        b.extent = c.dest_extent;
        b.recorded = c.recorded_tick;
        b.ram_then = std::move(c.rare_to_set().ram_then);
        b.address = c.memory[0].address;
        b.info = c.reg(CTX::RB_COPY_DEST_INFO);
        b.pitch = c.reg(CTX::RB_COPY_DEST_PITCH) & 0x3fff;
        b.rect_x = c.rect_x;
        b.rect_y = c.rect_y;
        b.rect_w = c.rect_w;
        b.rect_h = c.rect_h;
        b.traced = c.traced;
        b.is_float = !c.depth_resolve() && ((c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf) == 0xe;
        b.depth = c.depth_resolve();
        b.float_depth = (c.reg(CTX::RB_DEPTH_INFO) >> 16) & 1;
        b.stencil = r.stencil;
        b.encoded = r.encoded;
        b.encoded_from = r.encoded_from;
        b.serial = c.serial;
        b.kept = c.keep;
        b.float32 = r.float32;
        b.pair32 = r.pair32;
        if (const u32 sf = (c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf; !b.depth && (sf == 2 || sf == 3 || sf == 4 || sf == 5 || sf == 6 || sf == 7 || sf == 0xc)) {
            b.wide = true;
            b.packed10 = sf == 2;
        }
        slot.readbacks.push_back(std::move(b));
    }
    slot.kinds.clear();
    slot.traced = false;
    slot.makeup = recording_makeup;
    slot.parts = parts, slot.interp_cost = interp_cost_all;
    pack_weigh();
    job_now.commands += static_cast<u32>(commands.size());
    slot.phases.clear();
    if (phase_pool) slot.phases.swap(phase_notes);
    slot.makeup[0] += draws, slot.makeup[1] += copying;
    slot.draw_keys.clear();
    if (queries)
        for (size_t at = 0; const auto &c : commands) {
            const bool interpreted = at < was_interpreted.size() && was_interpreted[at];
            ++at;
            slot.kinds.push_back(c.what != X::render_command::kind::resolve ? 0 : c.copy ? 1 : 2);
            slot.traced |= c.traced;
            if (times.each)
                slot.draw_keys.push_back(c.what == X::render_command::kind::draw && c.ps && c.vs
                                             ? decltype(slot.draw_keys)::value_type{c.ps->hash, c.vs->hash, static_cast<u32>(c.ps->words.size()) | (interpreted ? 1u << 31 : 0u)}
                                             : decltype(slot.draw_keys)::value_type{});
        }
    was_interpreted.clear();
    batch_done = true;
    // What the cache keeps is the command processor's choice (texture_index, drop_textures):
    // trim_textures is not used while it keeps count.
    {
        const auto ns = [](auto from, auto to) { return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(to - from).count()); };
        job_now.before_ns += ns(t0, t1), job_now.textures_ns += ns(tr0, tr1), job_now.draws_ns += ns(tr2, tr3);
    }
    if (times.on) {
        times.targets += job_times::ms(t0, t1);
        times.record += job_times::ms(t1, t2);
        times.rec_textures += job_times::ms(tr0, tr1);
        times.rec_draws += job_times::ms(tr2, tr3);
        times.gpu += job_times::ms(t2, t3);
        times.commands += commands.size();
        times.resolves += resolves.size();
        if (++times.jobs % 500 == 0 && !times.quiet) {
            if (encode_census) {
                times.census_on = true;
                times.census_counts = {census_encodes, census_kept, census_dead, census_reads_decode, census_reads_display, census_reads_release};
                census_encodes = census_kept = census_dead = census_reads_decode = census_reads_display = census_reads_release = 0;
            }
            if (times.phases) {
                // The draws a stand-in drew for since the last (a general variant, or one with no pixel stage), and the interpreter's.
                static u64 stood{}, bare{}, mixed{}, slow{};
                std::fprintf(stderr, "[xenos phases] draws since the last with a stand-in: %llu (%llu of them with no pixel stage, %llu with the interpreter's vertices); the interpreter's: %llu\n",
                             (unsigned long long)(general_draws + open_draws - stood), (unsigned long long)(stageless_draws - bare), (unsigned long long)(mixed_draws - mixed),
                             (unsigned long long)(interp_draws - slow));
                stood = general_draws + open_draws, bare = stageless_draws, mixed = mixed_draws, slow = interp_draws;
            }
            times.print();
        }
    }
    return true;
}
#endif
