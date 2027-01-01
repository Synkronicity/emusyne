// What the files of the renderer share and no other file needs: Xenos's formats, floats, blending, sampling and topologies as
// Vulkan's; image barriers.
#pragma once
#ifdef JSM_VULKAN
#include <bit>
#include <cmath>

#include "helpers/test_env.h"
#include "render/vk_context.h"
#include "render/xenos_renderer_vk.h"
#include "vma/vk_mem_alloc.h"
// (Last: from here on a vkCmd call is the recorder's, in this header too.)
#include "render/xenos_recorder_calls_vk.h"

namespace {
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
#endif
