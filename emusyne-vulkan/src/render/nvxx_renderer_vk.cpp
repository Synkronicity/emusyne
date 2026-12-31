#include <filesystem>
#include <string>
#include <vector>
#include "render/nvxx_renderer_vk.h"
#include "render/vk_driver_info.h"
#include "helpers/console_diagnostics.h"
#include "helpers/report_unmodelled.h"
#include "helpers/work_pool.h"
#include "helpers/test_env.h"
#include "component/gpu/nvxx/texture/format.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <thread>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <optional>
#include <pthread.h>

#include "render/vk_context.h"
#include "vma/vk_mem_alloc.h"

namespace {
const u32 nvxx_vertex_spv[] = {
#include "nvxx.vert.spv.inc"
};
const u32 nvxx_stereo_vertex_spv[] = {
#include "nvxx_stereo.vert.spv.inc"
};
const u32 nvxx_plane_vertex_spv[] = {
#include "nvxx_plane.vert.spv.inc"
};
const u32 nvxx_stereo_plane_vertex_spv[] = {
#include "nvxx_stereo_plane.vert.spv.inc"
};
const u32 nvxx_wrap_vertex_spv[] = {
#include "nvxx_wrap.vert.spv.inc"
};
const u32 nvxx_stereo_wrap_vertex_spv[] = {
#include "nvxx_stereo_wrap.vert.spv.inc"
};
const u32 nvxx_plane_wrap_vertex_spv[] = {
#include "nvxx_plane_wrap.vert.spv.inc"
};
const u32 nvxx_stereo_plane_wrap_vertex_spv[] = {
#include "nvxx_stereo_plane_wrap.vert.spv.inc"
};
const u32 nvxx_cut_vertex_spv[] = {
#include "nvxx_cut.vert.spv.inc"
};
const u32 nvxx_stereo_cut_vertex_spv[] = {
#include "nvxx_stereo_cut.vert.spv.inc"
};
const u32 nvxx_wrap_cut_vertex_spv[] = {
#include "nvxx_wrap_cut.vert.spv.inc"
};
const u32 nvxx_stereo_wrap_cut_vertex_spv[] = {
#include "nvxx_stereo_wrap_cut.vert.spv.inc"
};
const u32 nvxx_fragment_spv[] = {
#include "nvxx.frag.spv.inc"
};
const u32 nvxx_depth_fragment_spv[] = {
#include "nvxx_depth.frag.spv.inc"
};
const u32 nvxx_depth_plane_fragment_spv[] = {
#include "nvxx_depth_plane.frag.spv.inc"
};
const u32 nvxx_blend_fragment_spv[] = {
#include "nvxx_blend.frag.spv.inc"
};
const u32 nvxx_blend_depth_fragment_spv[] = {
#include "nvxx_blend_depth.frag.spv.inc"
};
const u32 nvxx_blend_depth_plane_fragment_spv[] = {
#include "nvxx_blend_depth_plane.frag.spv.inc"
};
const u32 nvxx_uber_plain_fragment_spv[] = {
#include "nvxx_uber_plain.frag.spv.inc"
};
const u32 nvxx_uber_depth_fragment_spv[] = {
#include "nvxx_uber_depth.frag.spv.inc"
};
const u32 nvxx_uber_depth_plane_fragment_spv[] = {
#include "nvxx_uber_depth_plane.frag.spv.inc"
};
const u32 nvxx_uber_blend_fragment_spv[] = {
#include "nvxx_uber_blend.frag.spv.inc"
};
const u32 nvxx_uber_blend_depth_fragment_spv[] = {
#include "nvxx_uber_blend_depth.frag.spv.inc"
};
const u32 nvxx_uber_blend_depth_plane_fragment_spv[] = {
#include "nvxx_uber_blend_depth_plane.frag.spv.inc"
};
const u32 nvxx_dual_plain_fragment_spv[] = {
#include "nvxx_dual_plain.frag.spv.inc"
};
const u32 nvxx_dual_depth_fragment_spv[] = {
#include "nvxx_dual_depth.frag.spv.inc"
};
const u32 nvxx_reads_fragment_spv[] = {
#include "nvxx_reads.frag.spv.inc"
};
const u32 nvxx_reads_depth_fragment_spv[] = {
#include "nvxx_reads_depth.frag.spv.inc"
};
const u32 nvxx_reads_depth_plane_fragment_spv[] = {
#include "nvxx_reads_depth_plane.frag.spv.inc"
};
const u32 nvxx_transform_spv[] = {
#include "nvxx_transform.comp.spv.inc"
};
const u32 nvxx_transform_general_spv[] = {
#include "nvxx_transform_general.comp.spv.inc"
};
const u32 nvxx_raw_spv[] = {
#include "nvxx_raw.comp.spv.inc"
};
#if defined(NVXX_KEPT_VERTICES)
const u32 nvxx_kept_gather_spv[] = {
#include "nvxx_kept_gather.comp.spv.inc"
};
#endif
const u32 nvxx_indices_spv[] = {
#include "nvxx_indices.comp.spv.inc"
};
const u32 nvxx_overlay_spv[] = {
#include "nvxx_overlay.comp.spv.inc"
};
const u32 nvxx_copy_box_spv[] = {
#include "nvxx_copy_box.comp.spv.inc"
};
const u32 nvxx_copy_bounds_spv[] = {
#include "nvxx_copy_bounds.comp.spv.inc"
};
const u32 nvxx_transform_specialized_16_spv[] = {
#include "nvxx_transform_specialized_16.comp.spv.inc"
};
const u32 nvxx_transform_specialized_32_spv[] = {
#include "nvxx_transform_specialized_32.comp.spv.inc"
};
const u32 nvxx_transform_specialized_64_spv[] = {
#include "nvxx_transform_specialized_64.comp.spv.inc"
};
const u32 nvxx_transform_specialized_96_spv[] = {
#include "nvxx_transform_specialized_96.comp.spv.inc"
};
const u32 nvxx_transform_generated_spv[] = {
#include "nvxx_transform_generated.comp.spv.inc"
};
const u32 nvxx_trimmed_plain_spv[] = {
#include "nvxx_trimmed_plain.frag.spv.inc"
};
const u32 nvxx_trimmed_depth_spv[] = {
#include "nvxx_trimmed_depth.frag.spv.inc"
};
const u32 nvxx_trimmed_blend_spv[] = {
#include "nvxx_trimmed_blend.frag.spv.inc"
};
const u32 nvxx_trimmed_blend_depth_spv[] = {
#include "nvxx_trimmed_blend_depth.frag.spv.inc"
};
const u32 nvxx_trimmed_depth_plane_spv[] = {
#include "nvxx_trimmed_depth_plane.frag.spv.inc"
};
const u32 nvxx_trimmed_blend_depth_plane_spv[] = {
#include "nvxx_trimmed_blend_depth_plane.frag.spv.inc"
};
const u32 nvxx_clear_vertex_spv[] = {
#include "nvxx_clear.vert.spv.inc"
};
const u32 nvxx_clear_fragment_spv[] = {
#include "nvxx_clear.frag.spv.inc"
};
const u32 nvxx_blit_spv[] = {
#include "nvxx_blit.frag.spv.inc"
};
const u32 nvxx_zeta_colour_spv[] = {
#include "nvxx_zeta_colour.frag.spv.inc"
};
const u32 nvxx_colour_zeta_spv[] = {
#include "nvxx_colour_zeta.frag.spv.inc"
};
const u32 nvxx_zeta_form_spv[] = {
#include "nvxx_zeta_form.frag.spv.inc"
};
const u32 nvxx_zeta_y16_spv[] = {
#include "nvxx_zeta_y16.frag.spv.inc"
};
const u32 nvxx_probe_vertex_spv[] = {
#include "nvxx_probe.vert.spv.inc"
};
const u32 nvxx_probe_fragment_spv[] = {
#include "nvxx_probe.frag.spv.inc"
};

VkCompareOp compare_op(u32 value) {
    static constexpr VkCompareOp map[8] = {
        VK_COMPARE_OP_NEVER, VK_COMPARE_OP_LESS, VK_COMPARE_OP_EQUAL,
        VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_GREATER,
        VK_COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_GREATER_OR_EQUAL,
        VK_COMPARE_OP_ALWAYS,
    };
    return map[value & 7];
}

VkStencilOp stencil_op(u32 value) {
    static constexpr VkStencilOp map[9] = {
        VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_ZERO,
        VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_INCREMENT_AND_CLAMP,
        VK_STENCIL_OP_DECREMENT_AND_CLAMP, VK_STENCIL_OP_INVERT,
        VK_STENCIL_OP_INCREMENT_AND_WRAP, VK_STENCIL_OP_DECREMENT_AND_WRAP,
    };
    return map[std::min(value, 8u)];
}

// A factor as the blender takes it: on a target storing no alpha (NVxx::alpha_less_target), the destination's alpha is
// one, so DST_ALPHA is ONE and ONE_MINUS_DST_ALPHA and SRC_ALPHA_SATURATE (min(As, 1 - Ad)) are ZERO.
u32 effective_blend_factor(u32 value) {
    if (!(value & NVxx::alpha_less_target)) return value & 0xffff;
    switch (value & 0xffff) {
        case 0x0304: return 0x0001;
        case 0x0305: case 0x0308: return 0x0000;
        default: return value & 0xffff;
    }
}

// A factor of a generic pipeline's blend (uber_state): the fragment shader's second output (nvxx.frag blend_dual).
constexpr u32 by_shader = 0x5343;

VkBlendFactor blend_factor(u32 value) {
    switch (effective_blend_factor(value)) {
        case by_shader: return VK_BLEND_FACTOR_SRC1_COLOR;
        case 0x0000: return VK_BLEND_FACTOR_ZERO;
        case 0x0001: return VK_BLEND_FACTOR_ONE;
        case 0x0300: return VK_BLEND_FACTOR_SRC_COLOR;
        case 0x0301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 0x0302: return VK_BLEND_FACTOR_SRC_ALPHA;
        case 0x0303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 0x0304: return VK_BLEND_FACTOR_DST_ALPHA;
        case 0x0305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case 0x0306: return VK_BLEND_FACTOR_DST_COLOR;
        case 0x0307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case 0x0308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case 0x8001: return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case 0x8002: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        case 0x8003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
        case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
        default: return VK_BLEND_FACTOR_ONE;
    }
}

VkPolygonMode polygon_mode(u32 value) {
    switch (value) {
        case 0x1b00: return VK_POLYGON_MODE_POINT;
        case 0x1b01: return VK_POLYGON_MODE_LINE;
        default: return VK_POLYGON_MODE_FILL;
    }
}

bool shows_both_faces(const NVxx::graphics::render_state_t &state) {
    return !state.cull_enable ||
           (state.cull_face != 0x0404 && state.cull_face != 0x0405 && state.cull_face != 0x0408);
}

// The polygon offset applies by the enable of the mode its faces rasterise in: the front's, or the
// back's where only back faces show.
bool offset_enabled(const NVxx::graphics::render_state_t &state) {
    const u32 mode = state.cull_enable && state.cull_face == 0x0404 ? state.back_polygon_mode : state.front_polygon_mode;
    return mode == 0x1b00 ? state.offset_point != 0 : mode == 0x1b01 ? state.offset_line != 0 : state.offset_fill != 0;
}

// A DOT_ZW stage replaces depth.
bool writes_depth(const NVxx::graphics::render_state_t &state) {
    return state.w_buffer || state.depth_clamp == 1 || state.depth_replace;
}

// A clip range reaching past the depth buffer's range (0 to NVxx::zeta_most): depth
// there lies inside the range, so the draw keeps it where the rasteriser would clip it.
bool clip_past_buffer(const NVxx::graphics::draw_capture_t &draw) {
    const auto as_float = [](u32 bits) { f32 value; std::memcpy(&value, &bits, 4); return value; };
    const f32 scale = NVxx::zeta_most[(draw.surface_state.format >> 4) & 0xf];
    return as_float(draw.clip_min) < 0.f || as_float(draw.clip_max) > scale;
}

// FUNC_REVERSE_SUBTRACT_SIGNED (F005h) and FUNC_ADD_SIGNED (F006h); with a blender, the equation of each of
// their passes keeps the bit.
constexpr u32 signed_equation = 0x4000;

VkBlendOp blend_op(u32 value) {
    switch (value) {
        case 0x8006: case 0x8006 | signed_equation: return VK_BLEND_OP_ADD;
        case 0x800a: return VK_BLEND_OP_SUBTRACT;
        case 0x800b: case 0x800b | signed_equation: return VK_BLEND_OP_REVERSE_SUBTRACT;
        case 0x8007: return VK_BLEND_OP_MIN;
        case 0x8008: return VK_BLEND_OP_MAX;
        default: return VK_BLEND_OP_ADD;
    }
}

using colour_write = NVxx_renderer::colour_write;

u64 hash_render_state(const NVxx::graphics::render_state_t &state, bool dynamic, bool dynamic_polygon, bool shader_blends,
                      colour_write writing) {
    const bool blend = state.blend_enable != 0 && !shader_blends;
    std::array<u32, 20> key{blend, blend ? state.blend_sfactor : 0, blend ? state.blend_dfactor : 0,
                            blend ? state.blend_equation : 0,
                            shader_blends ? 0x100u | static_cast<u32>(writing) : state.color_mask,
                            writes_depth(state)};
    const u32 face_mode = state.cull_enable && state.cull_face == 0x0404 ? state.back_polygon_mode : state.front_polygon_mode;
    if (dynamic && !dynamic_polygon) key[7] = face_mode, key[8] = state.depth_clamp;
    if (!dynamic) {
        const bool stencil = state.stencil_test_enable != 0;
        const u32 more[] = {face_mode, state.cull_enable ? state.cull_face : 0, state.front_face,
                            state.depth_test_enable, state.depth_test_enable ? state.depth_func : 0, state.depth_mask,
                            stencil, stencil ? state.stencil_func : 0, stencil ? state.stencil_op_fail : 0,
                            stencil ? state.stencil_op_zfail : 0, stencil ? state.stencil_op_zpass : 0,
                            offset_enabled(state), state.depth_clamp};
        std::copy(std::begin(more), std::end(more), key.begin() + 7);
    }
    u64 hash = 1469598103934665603ull;
    for (u32 value : key) {
        hash ^= value;
        hash *= 1099511628211ull;
    }
    return hash;
}

VkPipelineColorBlendAttachmentState blend_attachment(const NVxx::graphics::render_state_t &state,
                                                     NVxx::target_blend target) {
    VkPipelineColorBlendAttachmentState attachment{};
    attachment.blendEnable = state.blend_enable ? VK_TRUE : VK_FALSE;
    attachment.srcColorBlendFactor = blend_factor(state.blend_sfactor);
    attachment.dstColorBlendFactor = blend_factor(state.blend_dfactor);
    attachment.colorBlendOp = blend_op(state.blend_equation);
    attachment.srcAlphaBlendFactor = blend_factor(state.blend_sfactor);
    attachment.dstAlphaBlendFactor = blend_factor(state.blend_dfactor);
    attachment.alphaBlendOp = blend_op(state.blend_equation);
    if (target != NVxx::target_blend::none) {
        attachment.blendEnable = VK_TRUE;
        attachment.srcColorBlendFactor = target == NVxx::target_blend::dst_alpha ? VK_BLEND_FACTOR_DST_ALPHA
                                                                                 : VK_BLEND_FACTOR_ONE;
        attachment.dstColorBlendFactor = VK_BLEND_FACTOR_SRC1_COLOR;
        attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_SRC1_ALPHA;
        attachment.colorBlendOp = attachment.alphaBlendOp = VK_BLEND_OP_ADD;
    }
    if (state.color_mask & 0x00000001u) attachment.colorWriteMask |= VK_COLOR_COMPONENT_B_BIT;
    if (state.color_mask & 0x00000100u) attachment.colorWriteMask |= VK_COLOR_COMPONENT_G_BIT;
    if (state.color_mask & 0x00010000u) attachment.colorWriteMask |= VK_COLOR_COMPONENT_R_BIT;
    if (state.color_mask & 0x01000000u) attachment.colorWriteMask |= VK_COLOR_COMPONENT_A_BIT;
    return attachment;
}

// The state of the generic pipeline that draws a draw's, where the blender's setting is built in: the shader makes the source
// and the target's factor (nvxx.frag blend_dual), so one setting serves every blend whose factors read no target, no blend and
// any channel mask, and a few more the rest. The rasteriser's is set while drawing but for the polygon mode and depth clamp.
constexpr u32 every_channel = 0x01010101u;
NVxx::graphics::render_state_t uber_state(const NVxx::graphics::render_state_t &state, NVxx::target_blend target, bool line_quads) {
    NVxx::graphics::render_state_t uber = state;
    const auto of_target = [](u32 factor) { return factor >= 0x0304 && factor <= 0x0308; };
    const auto blend = [&uber](u32 equation, u32 source, u32 factor, u32 mask = every_channel) {
        uber.blend_enable = 1;
        uber.blend_equation = equation, uber.blend_sfactor = source, uber.blend_dfactor = factor, uber.color_mask = mask;
    };
    const u32 equation = state.blend_equation & ~signed_equation;
    const u32 source = effective_blend_factor(state.blend_sfactor), factor = effective_blend_factor(state.blend_dfactor);
    if (target != NVxx::target_blend::none || !state.blend_enable) blend(0x8006, 1, by_shader);
    else if (equation == 0x8007 || equation == 0x8008) blend(equation, 1, 1);
    else if (equation == 0x8006 && source == 0x0306 && !factor) blend(0x8006, 1, by_shader); // the target times the source
    else {
        const u32 op = equation == 0x800a || equation == 0x800b ? equation : 0x8006;
        const bool own_mask = op == 0x800a || of_target(factor); // a channel left out has no way to keep the target's
        blend(op, of_target(source) ? source : 1, of_target(factor) ? factor : by_shader, own_mask ? state.color_mask : every_channel);
    }
    uber.w_buffer = writes_depth(state);
    uber.depth_replace = 0;
    uber.depth_clamp = 2;
    uber.front_polygon_mode = uber.back_polygon_mode =
        line_quads ? 0x1b02 : state.cull_enable && state.cull_face == 0x0404 ? state.back_polygon_mode : state.front_polygon_mode;
    uber.color_space_convert = 0;
    return uber;
}
} // namespace

VkCommandBuffer NVxx_renderer::begin_command() {
    VkCommandBufferAllocateInfo allocation{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocation.commandPool = command_pool;
    allocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocation.commandBufferCount = 1;
    VkCommandBuffer command{};
    vkAllocateCommandBuffers(ctx->device, &allocation, &command);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(command, &begin);
    return command;
}

void NVxx_renderer::submit_and_wait(VkCommandBuffer command, std::vector<VkCommandBuffer> before) {
    vkEndCommandBuffer(command);
    before.push_back(command);
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = static_cast<u32>(before.size());
    submit.pCommandBuffers = before.data();
    VkFenceCreateInfo fence_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence{};
    vkCreateFence(ctx->device, &fence_info, nullptr, &fence);
    check(vkQueueSubmit(ctx->queue, 1, &submit, fence), "vkQueueSubmit");
    {
        const timed_ns waiting{gpu_wait_ns};
        check(vkWaitForFences(ctx->device, 1, &fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
    }
    vkDestroyFence(ctx->device, fence, nullptr);
    vkFreeCommandBuffers(ctx->device, command_pool, static_cast<u32>(before.size()), before.data());
}

// IEEE arithmetic: the SignedZeroInfNanPreserve capability and its execution mode for 32-bit
// floats, core since SPIR-V 1.4, which MoltenVK compiles in Metal's safe math mode.
std::vector<u32> NVxx_renderer::shader_words(const u32 *code, size_t bytes, bool precise) const {
    static const char *nonce = test_env("NVXX_SHADER_NONCE");
    const size_t count = bytes / sizeof(u32);
    if ((!precise && !nonce) || count < 5) return {code, code + count};
    constexpr u32 op_name = 5, op_entry_point = 15, op_execution_mode = 16, op_capability = 17,
                  op_execution_mode_id = 331;
    constexpr u32 signed_zero_inf_nan_preserve = 4466, execution_mode_preserve = 4461;
    // OpSourceContinued, OpSource, OpSourceExtension and OpString come before the names.
    const auto ahead_of_names = [](u32 op) { return op == 2 || op == 3 || op == 4 || op == 7; };
    std::vector<u32> words(code, code + 5);
    bool capability = !precise, mode = !precise, named = !nonce;
    u32 entry = 0, interface = 0;
    for (size_t at = 5; at < count;) {
        const u32 length = code[at] >> 16, opcode = code[at] & 0xffff;
        if (!length || at + length > count) return {code, code + count};
        if (opcode == op_capability && code[at + 1] == signed_zero_inf_nan_preserve) capability = true;
        if (!capability && opcode != op_capability) {
            words.insert(words.end(), {2u << 16 | op_capability, signed_zero_inf_nan_preserve});
            capability = true;
        }
        // After the entry points, ahead of their execution modes.
        if (entry && !mode && opcode != op_entry_point) {
            words.insert(words.end(), {4u << 16 | op_execution_mode, entry, execution_mode_preserve, 32});
            mode = true;
        }
        // The first name, after the execution modes and the sources.
        if (entry && !named && opcode != op_entry_point && opcode != op_execution_mode &&
            opcode != op_execution_mode_id && !ahead_of_names(opcode)) {
            if (interface) {
                std::string name = "nonce_";
                for (const char *c = nonce; *c; ++c)
                    if (std::isalnum(static_cast<u8>(*c))) name += *c;
                std::vector<u32> text((name.size() + 4) / 4, 0);
                std::memcpy(text.data(), name.data(), name.size());
                words.insert(words.end(), {static_cast<u32>(2 + text.size()) << 16 | op_name, interface});
                words.insert(words.end(), text.begin(), text.end());
            }
            named = true;
        }
        if (opcode == op_entry_point && !entry && length > 3) {
            entry = code[at + 2];
            // The entry point's name, then its interface's variables.
            for (size_t word = at + 3; word < at + length; ++word)
                if (!(code[word] & 0xff) || !(code[word] & 0xff00) || !(code[word] & 0xff0000) ||
                    !(code[word] & 0xff000000)) {
                    if (word + 1 < at + length) interface = code[word + 1];
                    break;
                }
        }
        words.insert(words.end(), code + at, code + at + length);
        at += length;
    }
    return words;
}

VkShaderModule NVxx_renderer::load_draw_shader(const u32 *code, size_t bytes) {
    const std::vector<u32> words = shader_words(code, bytes, precise_math);
    return create_shader(words.data(), words.size() * sizeof(u32));
}

VkShaderModule NVxx_renderer::load_shader(const u32 *code, size_t bytes) {
    const std::vector<u32> words = shader_words(code, bytes, false);
    return create_shader(words.data(), words.size() * sizeof(u32));
}

namespace {
// Without NoPerspective on the values nvxx.vert hands on divided by w (locations 0 to 7).
std::vector<u32> interpolated_through_w(const u32 *code, size_t words) {
    constexpr u32 op_decorate = 71, op_nop = 1u << 16, no_perspective = 13, location = 30;
    std::vector<u32> out(code, code + words);
    std::set<u32> values;
    const auto each = [&](const auto &decoration) {
        for (size_t at = 5; at < words && out[at] >> 16; at += out[at] >> 16)
            if ((out[at] & 0xffff) == op_decorate && out[at] >> 16 >= 3) decoration(at);
    };
    each([&](size_t at) {
        if (out[at + 2] == location && out[at] >> 16 == 4 && out[at + 3] <= 7) values.insert(out[at + 1]);
    });
    each([&](size_t at) {
        if (out[at + 2] == no_perspective && values.contains(out[at + 1])) out[at] = out[at + 1] = out[at + 2] = op_nop;
    });
    return out;
}
}

VkShaderModule NVxx_renderer::create_shader(const u32 *code, size_t bytes) {
    std::vector<u32> patched;
    if (through_w) [[unlikely]] code = (patched = interpolated_through_w(code, bytes / sizeof(u32))).data();
    VkShaderModuleCreateInfo create{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    create.codeSize = bytes;
    create.pCode = code;
    VkShaderModule shader{};
    if (vkCreateShaderModule(ctx->device, &create, nullptr, &shader) != VK_SUCCESS)
        std::fprintf(stderr, "\nNVxx_renderer: shader module creation failed");
    return shader;
}

VkImageView NVxx_renderer::make_view(VkImage image, VkFormat format,
                                         VkImageAspectFlags aspect,
                                         VkImageViewType type, u32 layers, u32 levels, u32 first_layer) {
    VkImageViewCreateInfo create{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    create.image = image;
    create.viewType = type;
    create.format = format;
    create.subresourceRange = {aspect, 0, levels, first_layer, layers};
    VkImageView view{};
    vkCreateImageView(ctx->device, &create, nullptr, &view);
    return view;
}

void NVxx_renderer::image_barrier(VkCommandBuffer command, VkImage image,
                                      VkImageAspectFlags aspect,
                                      VkImageLayout &layout,
                                      VkImageLayout destination) {
    if (layout == destination) return;
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.oldLayout = layout;
    barrier.newLayout = destination;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    const auto access = [](VkImageLayout value) -> VkAccessFlags {
        switch (value) {
            case VK_IMAGE_LAYOUT_UNDEFINED: return 0;
            case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
                return VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                       VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            case VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR:
                return VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
            case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
                return VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
                return VK_ACCESS_TRANSFER_WRITE_BIT;
            case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
                return VK_ACCESS_TRANSFER_READ_BIT;
            default: return VK_ACCESS_SHADER_READ_BIT;
        }
    };
    barrier.srcAccessMask = access(layout);
    barrier.dstAccessMask = access(destination);
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                         0, nullptr, 1, &barrier);
    layout = destination;
}

// The driver ignores initial data from another device or driver version.
static std::string pipeline_cache_file(const VkPhysicalDeviceProperties &props) {
    if (const char *given = test_env("NVXX_PIPELINE_CACHE")) {
        if (!*given || !std::strcmp(given, "0")) return {};
        return given;
    }
    std::string base;
#if defined(_WIN32)
    if (const char *local = std::getenv("LOCALAPPDATA")) base = std::string(local) + "\\emusyne\\cache";
#elif defined(__APPLE__)
    if (const char *home = std::getenv("HOME")) base = std::string(home) + "/Library/Caches/emusyne";
#else
    if (const char *xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg) base = std::string(xdg) + "/emusyne";
    else if (const char *home = std::getenv("HOME")) base = std::string(home) + "/.cache/emusyne";
#endif
    if (base.empty()) return {};
    char name[96];
    std::snprintf(name, sizeof name, "nvxx-pipelines-%04x-%04x-%02x%02x%02x%02x.bin", props.vendorID, props.deviceID,
                  props.pipelineCacheUUID[0], props.pipelineCacheUUID[1], props.pipelineCacheUUID[2], props.pipelineCacheUUID[3]);
    return base + (base.back() == '/' || base.back() == '\\' ? "" : "/") + name;
}

#if defined(__APPLE__)
// MoltenVK's cache holds the MSL of every shader it was asked for, and compiles all of it when it is loaded:
// one whose compile failed, or that this build no longer has, costs its compile at every start. The file
// says which shaders it is for, and has the three caches one after another.
namespace {
struct cache_header {
    u64 magic{0x323043505858564eull}, shaders{}; // "NVXXPC02"
    u64 bytes[3]{};
};

u64 shader_hash() {
    u64 hash = 0xcbf29ce484222325ull;
    const auto add = [&](const u32 *words, size_t bytes) {
        for (size_t i = 0; i < bytes / sizeof(u32); ++i) hash = (hash ^ words[i]) * 0x100000001b3ull;
    };
    add(nvxx_vertex_spv, sizeof nvxx_vertex_spv);
    add(nvxx_stereo_vertex_spv, sizeof nvxx_stereo_vertex_spv);
    add(nvxx_plane_vertex_spv, sizeof nvxx_plane_vertex_spv);
    add(nvxx_stereo_plane_vertex_spv, sizeof nvxx_stereo_plane_vertex_spv);
    add(nvxx_wrap_vertex_spv, sizeof nvxx_wrap_vertex_spv);
    add(nvxx_stereo_wrap_vertex_spv, sizeof nvxx_stereo_wrap_vertex_spv);
    add(nvxx_plane_wrap_vertex_spv, sizeof nvxx_plane_wrap_vertex_spv);
    add(nvxx_stereo_plane_wrap_vertex_spv, sizeof nvxx_stereo_plane_wrap_vertex_spv);
    add(nvxx_cut_vertex_spv, sizeof nvxx_cut_vertex_spv);
    add(nvxx_stereo_cut_vertex_spv, sizeof nvxx_stereo_cut_vertex_spv);
    add(nvxx_wrap_cut_vertex_spv, sizeof nvxx_wrap_cut_vertex_spv);
    add(nvxx_stereo_wrap_cut_vertex_spv, sizeof nvxx_stereo_wrap_cut_vertex_spv);
    add(nvxx_fragment_spv, sizeof nvxx_fragment_spv);
    add(nvxx_depth_fragment_spv, sizeof nvxx_depth_fragment_spv);
    add(nvxx_depth_plane_fragment_spv, sizeof nvxx_depth_plane_fragment_spv);
    add(nvxx_blend_fragment_spv, sizeof nvxx_blend_fragment_spv);
    add(nvxx_blend_depth_fragment_spv, sizeof nvxx_blend_depth_fragment_spv);
    add(nvxx_blend_depth_plane_fragment_spv, sizeof nvxx_blend_depth_plane_fragment_spv);
    add(nvxx_reads_fragment_spv, sizeof nvxx_reads_fragment_spv);
    add(nvxx_reads_depth_fragment_spv, sizeof nvxx_reads_depth_fragment_spv);
    add(nvxx_reads_depth_plane_fragment_spv, sizeof nvxx_reads_depth_plane_fragment_spv);
    add(nvxx_transform_spv, sizeof nvxx_transform_spv);
    add(nvxx_transform_general_spv, sizeof nvxx_transform_general_spv);
    add(nvxx_transform_generated_spv, sizeof nvxx_transform_generated_spv);
    add(nvxx_transform_specialized_16_spv, sizeof nvxx_transform_specialized_16_spv);
    add(nvxx_transform_specialized_32_spv, sizeof nvxx_transform_specialized_32_spv);
    add(nvxx_transform_specialized_64_spv, sizeof nvxx_transform_specialized_64_spv);
    add(nvxx_transform_specialized_96_spv, sizeof nvxx_transform_specialized_96_spv);
    return hash;
}
}
#endif

void NVxx_renderer::open_pipeline_cache() {
    pipeline_cache_path = pipeline_cache_file(ctx->props);
    std::vector<char> initial;
    if (!pipeline_cache_path.empty())
        if (FILE *file = std::fopen(pipeline_cache_path.c_str(), "rb")) {
            std::fseek(file, 0, SEEK_END);
            const long size = std::ftell(file);
            std::fseek(file, 0, SEEK_SET);
            if (size > 0) {
                initial.resize(static_cast<size_t>(size));
                if (std::fread(initial.data(), 1, initial.size(), file) != initial.size()) initial.clear();
            }
            std::fclose(file);
        }
    pipeline_cache_kept = initial.size();
    const auto open = [&](const char *data, size_t bytes) {
        VkPipelineCacheCreateInfo create{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        create.initialDataSize = bytes;
        create.pInitialData = bytes ? data : nullptr;
        VkPipelineCache cache{};
        if (vkCreatePipelineCache(ctx->device, &create, nullptr, &cache) == VK_SUCCESS) return cache;
        create.initialDataSize = 0;
        create.pInitialData = nullptr;
        if (bytes && vkCreatePipelineCache(ctx->device, &create, nullptr, &cache) == VK_SUCCESS) return cache;
        return static_cast<VkPipelineCache>(VK_NULL_HANDLE);
    };
#if defined(__APPLE__)
    cache_header header;
    const u64 magic = header.magic;
    size_t at = sizeof header;
    bool ours = initial.size() >= sizeof header;
    if (ours) {
        std::memcpy(&header, initial.data(), sizeof header);
        ours = header.magic == magic && header.shaders == shader_hash() &&
               initial.size() - sizeof header == header.bytes[0] + header.bytes[1] + header.bytes[2];
    }
    if (!ours) initial.clear();
    for (u32 i = 0; i < 3; ++i) {
        const size_t bytes = ours ? static_cast<size_t>(header.bytes[i]) : 0;
        (i ? compile_caches[i - 1] : pipeline_cache) = open(initial.data() + (ours ? at : 0), bytes);
        at += bytes;
    }
#else
    pipeline_cache = open(initial.data(), initial.size());
    compile_caches[pipeline_compiler::draws] = compile_caches[pipeline_compiler::transforms] = pipeline_cache;
#endif
    if (std::getenv("NVXX_PIPELINE_CACHE_REPORT"))
        std::fprintf(stderr, "[nvxx] pipeline cache %s: %zu bytes loaded\n",
                     pipeline_cache_path.empty() ? "(none)" : pipeline_cache_path.c_str(), initial.size());
}

void NVxx_renderer::save_pipeline_cache() {
    if (!pipeline_cache || pipeline_cache_path.empty()) return;
    const std::lock_guard saving(compiler->saving);
    const auto contents = [&](VkPipelineCache cache, std::vector<char> &data) {
        VkResult result = VK_INCOMPLETE;
        for (i32 tries = 0; tries < 3 && result == VK_INCOMPLETE; ++tries) {
            size_t size = 0;
            if (vkGetPipelineCacheData(ctx->device, cache, &size, nullptr) != VK_SUCCESS || !size) return false;
            data.resize(size + size / 8);
            size = data.size();
            result = vkGetPipelineCacheData(ctx->device, cache, &size, data.data());
            data.resize(size);
        }
        return result == VK_SUCCESS;
    };
    std::vector<char> data;
#if defined(__APPLE__)
    if (compiler->failed.load(std::memory_order_relaxed)) return;
    cache_header header;
    header.shaders = shader_hash();
    data.resize(sizeof header);
    const VkPipelineCache caches[3]{pipeline_cache, compile_caches[0], compile_caches[1]};
    for (u32 i = 0; i < 3; ++i) {
        std::vector<char> part;
        if (!caches[i] || !contents(caches[i], part)) part.clear();
        header.bytes[i] = part.size();
        data.insert(data.end(), part.begin(), part.end());
    }
    std::memcpy(data.data(), &header, sizeof header);
#else
    if (!contents(pipeline_cache, data)) return;
#endif
    if (data.size() == pipeline_cache_kept) return;
    std::error_code ignored;
    std::filesystem::create_directories(std::filesystem::path(pipeline_cache_path).parent_path(), ignored);
    const std::string partial = pipeline_cache_path + ".part";
    if (FILE *file = std::fopen(partial.c_str(), "wb")) {
        const bool written = std::fwrite(data.data(), 1, data.size(), file) == data.size();
        std::fclose(file);
        if (written) std::filesystem::rename(partial, pipeline_cache_path, ignored);
        if (ignored) std::remove(partial.c_str());
        else if (written) pipeline_cache_kept = data.size();
    }
}

void NVxx_renderer::close_pipeline_cache() {
    if (!pipeline_cache) return;
    save_pipeline_cache();
    for (VkPipelineCache &cache : compile_caches) {
        if (cache && cache != pipeline_cache) vkDestroyPipelineCache(ctx->device, cache, nullptr);
        cache = VK_NULL_HANDLE;
    }
    vkDestroyPipelineCache(ctx->device, pipeline_cache, nullptr);
    pipeline_cache = VK_NULL_HANDLE;
}

// Vulkan orders local reads within a draw only under rasterization-order attachment access, which
// Metal's framebuffer fetch gives where MoltenVK reads through it; a MoltenVK reading the
// attachment as a texture sees what the rendering began with.
bool NVxx_renderer::local_read_ordered() {
    const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    VkShaderModule vertex = load_shader(nvxx_probe_vertex_spv, sizeof nvxx_probe_vertex_spv);
    VkShaderModule fragment = load_shader(nvxx_probe_fragment_spv, sizeof nvxx_probe_fragment_spv);
    VkImage image{};
    VmaAllocation image_allocation{};
    VkImageView view{};
    VkDescriptorSetLayout set_layout{};
    VkPipelineLayout layout{};
    VkDescriptorPool pool{};
    VkPipeline pipeline{};
    host_buffer readback{};
    u32 pixel = 0;
    [&] {
        if (!vertex || !fragment) return;
        VkImageCreateInfo create{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        create.imageType = VK_IMAGE_TYPE_2D;
        create.format = format;
        create.extent = {1, 1, 1};
        create.mipLevels = create.arrayLayers = 1;
        create.samples = VK_SAMPLE_COUNT_1_BIT;
        create.tiling = VK_IMAGE_TILING_OPTIMAL;
        create.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        VmaAllocationCreateInfo allocation{};
        allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        if (vmaCreateImage(allocator, &create, &allocation, &image, &image_allocation, nullptr) != VK_SUCCESS) return;
        if (!(view = make_view(image, format, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_VIEW_TYPE_2D, 1, 1))) return;
        if (!ensure_buffer(readback, 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, false)) return;

        const VkDescriptorSetLayoutBinding binding{0, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
                                                   nullptr};
        VkDescriptorSetLayoutCreateInfo dsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dsl.bindingCount = 1;
        dsl.pBindings = &binding;
        if (vkCreateDescriptorSetLayout(ctx->device, &dsl, nullptr, &set_layout) != VK_SUCCESS) return;
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &set_layout;
        if (vkCreatePipelineLayout(ctx->device, &pli, nullptr, &layout) != VK_SUCCESS) return;
        const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1};
        VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpi.maxSets = 1;
        dpi.poolSizeCount = 1;
        dpi.pPoolSizes = &size;
        if (vkCreateDescriptorPool(ctx->device, &dpi, nullptr, &pool) != VK_SUCCESS) return;
        VkDescriptorSetAllocateInfo dsa{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsa.descriptorPool = pool;
        dsa.descriptorSetCount = 1;
        dsa.pSetLayouts = &set_layout;
        VkDescriptorSet set{};
        if (vkAllocateDescriptorSets(ctx->device, &dsa, &set) != VK_SUCCESS) return;
        const VkDescriptorImageInfo target{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR};
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = set;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
        write.pImageInfo = &target;
        vkUpdateDescriptorSets(ctx->device, 1, &write, 0, nullptr);

        VkPipelineShaderStageCreateInfo shaders[2]{{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                                   {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
        shaders[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        shaders[0].module = vertex;
        shaders[0].pName = "main";
        shaders[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        shaders[1].module = fragment;
        shaders[1].pName = "main";
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        const VkViewport viewport{0.f, 0.f, 1.f, 1.f, 0.f, 1.f};
        const VkRect2D scissor{{0, 0}, {1, 1}};
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = vp.scissorCount = 1;
        vp.pViewports = &viewport;
        vp.pScissors = &scissor;
        VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        raster.cullMode = VK_CULL_MODE_NONE;
        raster.lineWidth = 1.f;
        VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        VkPipelineColorBlendAttachmentState attachment{};
        attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                                    VK_COLOR_COMPONENT_A_BIT;
        VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        blend.attachmentCount = 1;
        blend.pAttachments = &attachment;
        const u32 colour_input = 0;
        VkRenderingInputAttachmentIndexInfoKHR inputs{VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO_KHR};
        inputs.colorAttachmentCount = 1;
        inputs.pColorAttachmentInputIndices = &colour_input;
        VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        rendering.pNext = &inputs;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachmentFormats = &format;
        VkGraphicsPipelineCreateInfo gpi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gpi.pNext = &rendering;
        gpi.stageCount = 2;
        gpi.pStages = shaders;
        gpi.pVertexInputState = &vi;
        gpi.pInputAssemblyState = &ia;
        gpi.pViewportState = &vp;
        gpi.pRasterizationState = &raster;
        gpi.pMultisampleState = &multisample;
        gpi.pDepthStencilState = &depth;
        gpi.pColorBlendState = &blend;
        gpi.layout = layout;
        if (vkCreateGraphicsPipelines(ctx->device, VK_NULL_HANDLE, 1, &gpi, nullptr, &pipeline) != VK_SUCCESS) return;

        VkCommandBuffer command = begin_command();
        VkImageMemoryBarrier to_drawn{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        to_drawn.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
        to_drawn.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        to_drawn.newLayout = VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR;
        to_drawn.srcQueueFamilyIndex = to_drawn.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_drawn.image = image;
        to_drawn.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &to_drawn);
        VkRenderingAttachmentInfo colour{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        colour.imageView = view;
        colour.imageLayout = VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR;
        colour.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        colour.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo info{VK_STRUCTURE_TYPE_RENDERING_INFO};
        info.renderArea = scissor;
        info.layerCount = 1;
        info.colorAttachmentCount = 1;
        info.pColorAttachments = &colour;
        ctx->CmdBeginRendering(command, &info);
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
        vkCmdDraw(command, 6, 1, 0, 0);
        ctx->CmdEndRendering(command);
        VkImageMemoryBarrier to_copy = to_drawn;
        to_copy.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        to_copy.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        to_copy.oldLayout = VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR;
        to_copy.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &to_copy);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {1, 1, 1};
        vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer, 1, &copy);
        submit_and_wait(command);
        vmaInvalidateAllocation(allocator, static_cast<VmaAllocation>(readback.allocation), 0, VK_WHOLE_SIZE);
        std::memcpy(&pixel, readback.map, sizeof pixel);
    }();
    if (pipeline) vkDestroyPipeline(ctx->device, pipeline, nullptr);
    if (pool) vkDestroyDescriptorPool(ctx->device, pool, nullptr);
    if (layout) vkDestroyPipelineLayout(ctx->device, layout, nullptr);
    if (set_layout) vkDestroyDescriptorSetLayout(ctx->device, set_layout, nullptr);
    if (view) vkDestroyImageView(ctx->device, view, nullptr);
    if (image) vmaDestroyImage(allocator, image, image_allocation);
    destroy_buffer(readback);
    if (vertex) vkDestroyShaderModule(ctx->device, vertex, nullptr);
    if (fragment) vkDestroyShaderModule(ctx->device, fragment, nullptr);
    const u32 red = pixel & 0xff;
    std::fprintf(stderr, "\nNVxx_renderer: local read %s earlier fragments of a draw (%u of 128)",
                 red >= 127 && red <= 129 ? "sees" : "misses", red);
    return red >= 127 && red <= 129;
}

bool NVxx_renderer::setup(vk_context *context) {
    ctx = context;
    if (!ctx || !ctx->dynamic_rendering || !ctx->CmdBeginRendering ||
        !ctx->CmdEndRendering) {
        std::fprintf(stderr, "\nNVxx_renderer: dynamic rendering is unavailable");
        return false;
    }
    VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool.queueFamilyIndex = ctx->queue_family;
    if (vkCreateCommandPool(ctx->device, &pool, nullptr, &command_pool) != VK_SUCCESS)
        return false;
    if ((gpu_timing || test_env("NVXX_GPU_TIMING")) && ctx->props.limits.timestampPeriod > 0) {
        VkQueryPoolCreateInfo timing{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        timing.queryType = VK_QUERY_TYPE_TIMESTAMP;
        timing.queryCount = 3;
        if (vkCreateQueryPool(ctx->device, &timing, nullptr, &timing_pool) != VK_SUCCESS) timing_pool = VK_NULL_HANDLE;
    }
    VmaAllocatorCreateInfo allocator_info{};
    allocator_info.instance = ctx->instance;
    allocator_info.physicalDevice = ctx->phys;
    allocator_info.device = ctx->device;
    allocator_info.vulkanApiVersion = VK_API_VERSION_1_2;
    // An integrated GPU's device-local heap is a small slice of system memory (256 MB on a Ryzen 4650U's Vega).
    // Past it, VMA would give each new image its own device memory, and AMD's Windows driver allows 4096 of
    // those: held to the heap's size, VMA takes the next memory type, in shared blocks, from the same RAM.
    VkDeviceSize heap_limits[VK_MAX_MEMORY_HEAPS];
    std::fill(std::begin(heap_limits), std::end(heap_limits), VK_WHOLE_SIZE);
    if (ctx->props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
        VkPhysicalDeviceMemoryProperties memory{};
        vkGetPhysicalDeviceMemoryProperties(ctx->phys, &memory);
        for (u32 h = 0; h < memory.memoryHeapCount; ++h)
            if (memory.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) heap_limits[h] = memory.memoryHeaps[h].size;
        allocator_info.pHeapSizeLimit = heap_limits;
    }
    if (vmaCreateAllocator(&allocator_info, &allocator) != VK_SUCCESS) return false;
    open_pipeline_cache();
    make_ring(staging_ring, staging_ring_bytes, true);
    make_ring(decode_ring, decode_ring_bytes, false);
    batch.inputs.resize(static_cast<size_t>(1) << 20);
    batch.inputs.clear();
    batch.indices.resize(static_cast<size_t>(1) << 20);
    batch.indices.clear();

    if (precise_math) std::fprintf(stderr, "\nNVxx_renderer: precise shader math (IEEE, not fast math)");
    if (const char *value = test_env("NVXX_EXACT_EDGES")) exact_edges = std::atoi(value) != 0;
    if (exact_edges) std::fprintf(stderr, "\nNVxx_renderer: above 1x, a clip's edges sampled as at 1x");
    if (stereo && !ctx->multiview) {
        std::fprintf(stderr, "\nNVxx_renderer: no multiview on this device, so no stereo");
        stereo = false;
    }
    if (stereo) {
        if (const char *value = test_env("NVXX_STEREO_FLAT_2D")) flat_2d = std::atoi(value) != 0;
        std::fprintf(stderr, "\nNVxx_renderer: stereo (two eyes a target, multiview%s)",
                     flat_2d ? "" : "; 2D at its own w too");
    }
    // Intel's hands its pixels wrong values across a triangle with a corner almost on the eye's plane, a billion pixels out (a
    // wedge of Doom 3's floor lit by streaks): they go through w there, such a corner in moderate numbers (nvxx.vert).
    if (ctx->props.vendorID == 0x8086) through_w = 0x20000000u;
    if (const char *value = test_env("NVXX_THROUGH_W")) through_w = std::atoi(value) ? 0x20000000u : 0u;
    // NVIDIA's rasteriser goes wrong at times on triangles that reach behind the eye, and is given none (nvxx.vert).
    bool eye_cut = ctx->clip_distance && ctx->props.vendorID == 0x10de;
    if (const char *value = test_env("NVXX_EYE_CUT")) eye_cut = ctx->clip_distance && std::atoi(value) != 0;
    if (eye_cut)
        vertex_shader = stereo ? load_draw_shader(nvxx_stereo_cut_vertex_spv, sizeof nvxx_stereo_cut_vertex_spv)
                               : load_draw_shader(nvxx_cut_vertex_spv, sizeof nvxx_cut_vertex_spv);
    else
        vertex_shader = stereo ? load_draw_shader(nvxx_stereo_vertex_spv, sizeof nvxx_stereo_vertex_spv)
                               : load_draw_shader(nvxx_vertex_spv, sizeof nvxx_vertex_spv);
    // AMD's rasterisers interpolate w wrongly across what clipping at the eye's plane leaves of a triangle
    // (Riddick's shadow volumes); NVIDIA's and Apple's draw them right, and pay nothing for the plane.
    w_plane = ctx->fragment_barycentric && ctx->props.vendorID == 0x1002; // AMD
    // NVIDIA and Intel draw what the rasteriser clips by depth wrongly: triangles on the far plane lose parts (The Cat in
    // the Hat's clouds), and what is left of a clipped one meets its own depth at EQUAL only here and there (Halo 2's
    // flashlight). There every draw's depth is culled pixel by pixel, as the card does; Apple's and AMD's clip right, and
    // culling would cost Apple's up to 8% of a frame (Jade Empire).
    range_by_pixel = ctx->props.vendorID == 0x10de || ctx->props.vendorID == 0x8086;
    if (const char *value = test_env("NVXX_RANGE_BY_PIXEL")) range_by_pixel = std::atoi(value) != 0;
    if (const char *value = test_env("NVXX_W_PAST_FAR")) w_past_far = std::atoi(value) != 0;
    if (const char *value = test_env("NVXX_W_PLANE")) w_plane = ctx->fragment_barycentric && std::atoi(value) != 0;
    if (w_plane)
        plane_vertex_shader = stereo ? load_draw_shader(nvxx_stereo_plane_vertex_spv, sizeof nvxx_stereo_plane_vertex_spv)
                                     : load_draw_shader(nvxx_plane_vertex_spv, sizeof nvxx_plane_vertex_spv);
    if (eye_cut)
        wrap_vertex_shader = stereo ? load_draw_shader(nvxx_stereo_wrap_cut_vertex_spv, sizeof nvxx_stereo_wrap_cut_vertex_spv)
                                    : load_draw_shader(nvxx_wrap_cut_vertex_spv, sizeof nvxx_wrap_cut_vertex_spv);
    else
        wrap_vertex_shader = stereo ? load_draw_shader(nvxx_stereo_wrap_vertex_spv, sizeof nvxx_stereo_wrap_vertex_spv)
                                    : load_draw_shader(nvxx_wrap_vertex_spv, sizeof nvxx_wrap_vertex_spv);
    if (plane_vertex_shader)
        plane_wrap_vertex_shader = stereo ? load_draw_shader(nvxx_stereo_plane_wrap_vertex_spv, sizeof nvxx_stereo_plane_wrap_vertex_spv)
                                          : load_draw_shader(nvxx_plane_wrap_vertex_spv, sizeof nvxx_plane_wrap_vertex_spv);
    w_plane = plane_vertex_shader != VK_NULL_HANDLE;
    if (w_plane) std::fprintf(stderr, "\nNVxx_renderer: a w-buffer's depth from each triangle's own vertices");
    fragment_shader = load_draw_shader(nvxx_fragment_spv, sizeof nvxx_fragment_spv);
    depth_fragment_shader = load_draw_shader(nvxx_depth_fragment_spv, sizeof nvxx_depth_fragment_spv);
    if (w_plane) depth_plane_fragment_shader = load_draw_shader(nvxx_depth_plane_fragment_spv, sizeof nvxx_depth_plane_fragment_spv);
    if (ctx->frag_stores_atomics &&
        ensure_buffer(far_reads, target_kind_limit / 8, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, false))
        std::memset(far_reads.map, 0, far_reads.capacity);
    if (ctx->dual_source_blend && far_reads.buffer) {
        blend_fragment_shader = load_draw_shader(nvxx_blend_fragment_spv, sizeof nvxx_blend_fragment_spv);
        blend_depth_fragment_shader = load_draw_shader(nvxx_blend_depth_fragment_spv, sizeof nvxx_blend_depth_fragment_spv);
        if (w_plane)
            blend_depth_plane_fragment_shader =
                load_draw_shader(nvxx_blend_depth_plane_fragment_spv, sizeof nvxx_blend_depth_plane_fragment_spv);
    }
    // NVXX_LOCAL_READ=0 (tests): a GPU with the local read draws as one without it.
    const char *local_read = test_env("NVXX_LOCAL_READ");
    if (!stereo && !ctx->dynamic_blend && ctx->local_read && far_reads.buffer && local_read_ordered() &&
        !(local_read && std::atoi(local_read) == 0)) {
        reads_fragment_shader = load_draw_shader(nvxx_reads_fragment_spv, sizeof nvxx_reads_fragment_spv);
        reads_depth_fragment_shader = load_draw_shader(nvxx_reads_depth_fragment_spv, sizeof nvxx_reads_depth_fragment_spv);
        if (w_plane)
            reads_depth_plane_fragment_shader =
                load_draw_shader(nvxx_reads_depth_plane_fragment_spv, sizeof nvxx_reads_depth_plane_fragment_spv);
    }
    // The generic pipelines' (prebuild_generic): Apple's are the reading ones, above.
    if (!shader_blends() && ctx->props.vendorID != 0x5143) {
        const auto uber = [this](u32 variant, const auto &code) { uber_shaders[variant] = load_draw_shader(code, sizeof code); };
        uber(0, nvxx_uber_plain_fragment_spv);
        uber(1, nvxx_uber_depth_fragment_spv);
        if (w_plane) uber(5, nvxx_uber_depth_plane_fragment_spv);
        if (blend_fragment_shader) {
            uber(2, nvxx_uber_blend_fragment_spv);
            uber(3, nvxx_uber_blend_depth_fragment_spv);
            if (w_plane) uber(7, nvxx_uber_blend_depth_plane_fragment_spv);
        }
        if (ctx->dual_source_blend && ctx->dynamic_raster && !ctx->dynamic_blend && !w_plane) {
            dual_shaders[0] = load_draw_shader(nvxx_dual_plain_fragment_spv, sizeof nvxx_dual_plain_fragment_spv);
            dual_shaders[1] = load_draw_shader(nvxx_dual_depth_fragment_spv, sizeof nvxx_dual_depth_fragment_spv);
            range_by_pixel = true; // the depth clamp is built in there: on for all, and each draw's range the shader's
        }
    }
    if (!vertex_shader || !fragment_shader) return false;
    clear_vertex = load_shader(nvxx_clear_vertex_spv, sizeof nvxx_clear_vertex_spv);
    blit_fragment = load_shader(nvxx_blit_spv, sizeof nvxx_blit_spv);
    zeta_colour_fragment = load_shader(nvxx_zeta_colour_spv, sizeof nvxx_zeta_colour_spv);
    colour_zeta_fragment = load_shader(nvxx_colour_zeta_spv, sizeof nvxx_colour_zeta_spv);
    zeta_y16_fragment = load_shader(nvxx_zeta_y16_spv, sizeof nvxx_zeta_y16_spv);
    zeta_form_fragment = load_shader(nvxx_zeta_form_spv, sizeof nvxx_zeta_form_spv);
    clear_fragment = load_shader(nvxx_clear_fragment_spv, sizeof nvxx_clear_fragment_spv);

    std::array<VkDescriptorSetLayoutBinding, 14> bindings{};
    for (u32 i = 0; i < 4; ++i) {
        bindings[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                       VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        bindings[5 + i] = {5 + i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        bindings[9 + i] = {9 + i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    }
    bindings[4] = {4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    bindings[13] = {13, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo dsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dsl.bindingCount = static_cast<u32>(bindings.size());
    dsl.pBindings = bindings.data();
    if (vkCreateDescriptorSetLayout(ctx->device, &dsl, nullptr,
                                    &descriptor_layout) != VK_SUCCESS)
        return false;
    if (!add_descriptor_pool()) return false;
    const size_t alignment = std::max<size_t>(1, ctx->props.limits.minUniformBufferOffsetAlignment);
    state_stride = (sizeof(draw_state_gpu) + alignment - 1) / alignment * alignment;
    std::array<VkDescriptorSetLayoutBinding, vertex_set_buffers> vertex_bindings{};
    for (u32 i = 0; i < vertex_bindings.size(); ++i)
        vertex_bindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                              VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    dsl.bindingCount = static_cast<u32>(vertex_bindings.size());
    dsl.pBindings = vertex_bindings.data();
    if (vkCreateDescriptorSetLayout(ctx->device, &dsl, nullptr, &vertex_layout) != VK_SUCCESS)
        return false;
    const VkDescriptorPoolSize vertex_sizes{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, static_cast<u32>(vertex_bindings.size())};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = 1;
    dpi.poolSizeCount = 1;
    dpi.pPoolSizes = &vertex_sizes;
    if (vkCreateDescriptorPool(ctx->device, &dpi, nullptr, &vertex_pool) != VK_SUCCESS)
        return false;
    vertex_binding_count = static_cast<u32>(vertex_bindings.size());
    if (const char *v = test_env("NVXX_RENDERS_IN_FLIGHT")) renders_in_flight = std::clamp<size_t>(std::strtoul(v, nullptr, 10), 1, 8);
    else renders_in_flight = 6;
    std::vector<VkDescriptorSetLayout> set_layouts{descriptor_layout, vertex_layout};
    if (shader_blends()) {
        const VkDescriptorSetLayoutBinding pixel{0, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
                                                 nullptr};
        dsl.bindingCount = 1;
        dsl.pBindings = &pixel;
        if (vkCreateDescriptorSetLayout(ctx->device, &dsl, nullptr, &pixel_layout) != VK_SUCCESS) return false;
        set_layouts.push_back(pixel_layout);
    }
    using push = draw_push;
    VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                              0, sizeof(push)};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = static_cast<u32>(set_layouts.size());
    pli.pSetLayouts = set_layouts.data();
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &range;
    if (vkCreatePipelineLayout(ctx->device, &pli, nullptr, &pipeline_layout) != VK_SUCCESS)
        return false;

    transform_shader = load_shader(nvxx_transform_spv, sizeof nvxx_transform_spv);
    transform_generator = std::make_unique<nvxx_program_generator>(
        std::span(nvxx_transform_generated_spv, sizeof nvxx_transform_generated_spv / sizeof(u32)));
    if (!transform_generator->usable()) transform_generator.reset();
    transform_specialized_shaders[0] = load_shader(nvxx_transform_specialized_16_spv, sizeof nvxx_transform_specialized_16_spv);
    transform_specialized_shaders[1] = load_shader(nvxx_transform_specialized_32_spv, sizeof nvxx_transform_specialized_32_spv);
    transform_specialized_shaders[2] = load_shader(nvxx_transform_specialized_64_spv, sizeof nvxx_transform_specialized_64_spv);
    transform_specialized_shaders[3] = load_shader(nvxx_transform_specialized_96_spv, sizeof nvxx_transform_specialized_96_spv);
    const VkPushConstantRange transform_range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(u32)};
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &transform_range;
    if (!transform_shader || vkCreatePipelineLayout(ctx->device, &pli, nullptr, &transform_layout) != VK_SUCCESS)
        return false;
    transform_pipeline = build_transform(nullptr, transform_shader);
    {
        raw_shader = load_shader(nvxx_raw_spv, sizeof nvxx_raw_spv);
        VkComputePipelineCreateInfo compute{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        compute.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        compute.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        compute.stage.module = raw_shader;
        compute.stage.pName = "main";
        compute.layout = transform_layout;
        if (!raw_shader || vkCreateComputePipelines(ctx->device, pipeline_cache, 1, &compute, nullptr, &raw_pipeline) != VK_SUCCESS)
            raw_pipeline = VK_NULL_HANDLE;
        if (!raw_pipeline) raw_fetch = 0;
#if defined(NVXX_KEPT_VERTICES)
        gather_shader = load_shader(nvxx_kept_gather_spv, sizeof nvxx_kept_gather_spv);
        compute.stage.module = gather_shader;
        if (!gather_shader ||
            vkCreateComputePipelines(ctx->device, pipeline_cache, 1, &compute, nullptr, &gather_pipeline) != VK_SUCCESS)
            gather_pipeline = VK_NULL_HANDLE;
#endif
    }
    {
        index_shader = load_shader(nvxx_indices_spv, sizeof nvxx_indices_spv);
        const VkPushConstantRange index_range{VK_SHADER_STAGE_COMPUTE_BIT, 0, 3 * sizeof(u32)};
        pli.pPushConstantRanges = &index_range;
        VkComputePipelineCreateInfo compute{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        compute.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        compute.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        compute.stage.module = index_shader;
        compute.stage.pName = "main";
        if (index_shader && vkCreatePipelineLayout(ctx->device, &pli, nullptr, &index_layout) == VK_SUCCESS) {
            compute.layout = index_layout;
            if (vkCreateComputePipelines(ctx->device, pipeline_cache, 1, &compute, nullptr, &index_pipeline) != VK_SUCCESS)
                index_pipeline = VK_NULL_HANDLE;
        }
        if (const char *value = test_env("NVXX_GPU_INDICES"); value && std::atoi(value) == 0) gpu_indices = false;
        index_check = test_env("NVXX_INDEX_CHECK") != nullptr;
        if (!index_pipeline) gpu_indices = false;
        if (index_check) std::fprintf(stderr, "\nNVxx_renderer: index check mode on\n");
        pli.pPushConstantRanges = &transform_range;
    }
    if (!transform_pipeline) return false;
    {
        overlay_shader = load_shader(nvxx_overlay_spv, sizeof nvxx_overlay_spv);
        std::array<VkDescriptorSetLayoutBinding, 2> bindings{};
        for (u32 i = 0; i < bindings.size(); ++i)
            bindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo set_info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        set_info.bindingCount = static_cast<u32>(bindings.size());
        set_info.pBindings = bindings.data();
        const VkPushConstantRange overlay_range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(overlay_push)};
        VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layout_info.setLayoutCount = 1;
        layout_info.pSetLayouts = &overlay_set_layout;
        layout_info.pushConstantRangeCount = 1;
        layout_info.pPushConstantRanges = &overlay_range;
        const VkDescriptorPoolSize sizes{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * 256};
        VkDescriptorPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pool_info.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        pool_info.maxSets = 256;
        pool_info.poolSizeCount = 1;
        pool_info.pPoolSizes = &sizes;
        VkComputePipelineCreateInfo compute{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        compute.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        compute.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        compute.stage.module = overlay_shader;
        compute.stage.pName = "main";
        if (overlay_shader &&
            vkCreateDescriptorSetLayout(ctx->device, &set_info, nullptr, &overlay_set_layout) == VK_SUCCESS &&
            vkCreatePipelineLayout(ctx->device, &layout_info, nullptr, &overlay_layout) == VK_SUCCESS &&
            vkCreateDescriptorPool(ctx->device, &pool_info, nullptr, &overlay_pool) == VK_SUCCESS) {
            compute.layout = overlay_layout;
            if (vkCreateComputePipelines(ctx->device, pipeline_cache, 1, &compute, nullptr, &overlay_pipeline) != VK_SUCCESS)
                overlay_pipeline = VK_NULL_HANDLE;
        }
        if (const char *value = test_env("NVXX_OVERLAY_GPU"); value && std::atoi(value) == 0) overlay_gpu = false;
        overlay_check = test_env("NVXX_OVERLAY_CHECK") != nullptr;
        if (overlay_check) std::fprintf(stderr, "\nNVxx_renderer: overlay check mode on\n");
    }
    make_texture_decode();
    make_copy_box();
    make_scratch();
    vertex_check = test_env("NVXX_VERTEX_CHECK") != nullptr;
#if !defined(__APPLE__)
    // A draw's vertex arrays decoded on the GPU: the render thread is the busier one here.
    if (ctx->props.vendorID != 0x5143 && raw_pipeline) raw_fetch = 2;
#endif
    if (const char *value = test_env("NVXX_RAW_FETCH")) raw_fetch = std::clamp(std::atoi(value), 0, 2);
    if (ctx->props.vendorID == 0x5143) {
        // Before E031.50 Qualcomm's compiler builds the generic pipelines alone (render/vk_driver_info.h).
        VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
        vkGetPhysicalDeviceProperties2(ctx->phys, &properties);
        if (const unsigned compiler = qualcomm_compiler_version(driver.driverInfo);
            compiler && compiler < qualcomm_compiler_specializes) {
            specializing = false;
            std::fprintf(stderr, "NVxx_renderer: Qualcomm shader compiler E%03u.%02u: the generic pipelines only\n",
                         compiler / 100, compiler % 100);
        }
    }
    if (const char *value = test_env("NVXX_SPECIALIZE")) specializing = std::atoi(value) != 0;
    fold_key_modes = ctx->props.vendorID != 0x5143; // Qualcomm
    if (ctx->props.vendorID == 0x5143) transform_slots_max = 32;
    generate_transforms = ctx->props.vendorID != 0x5143;
#if defined(__APPLE__)
    generate_transforms = false;
#endif
    if (const char *value = test_env("NVXX_GENERATE")) generate_transforms = std::atoi(value) != 0;
    if (!transform_generator) generate_transforms = false;
    // The XF holds 136 instructions.
    transform_words_most = generate_transforms ? 136 : transform_specialized_shaders[0] ? std::min<i64>(transform_slots_max, 96) : -1;
    trim_draws = ctx->props.vendorID != 0x5143;
#if defined(__APPLE__)
    trim_draws = false;
#endif
    if (const char *value = test_env("NVXX_TRIM")) trim_draws = std::atoi(value) != 0;
    if (vertex_check) std::fprintf(stderr, "\nNVxx_renderer: vertex check mode on");
    // Before any draw asks for a pipeline, and the pack queued once the generic pipelines are built.
    open_shader_pack();
    const bool all_dynamic = shader_blends() && ctx->dynamic_raster && ctx->dynamic_polygon;
    if (!all_dynamic) specialized_transform({0});
    if (all_dynamic) start_fixed();
    prebuild_generic();

    std::vector<u8> white{255, 255, 255, 255};
    white_texture = make_texture(1, 1, 1, white);
    white_volume = make_texture(1, 1, 1, white, 1, 1);
    initialized = white_texture.view != VK_NULL_HANDLE && white_volume.view != VK_NULL_HANDLE;
    return initialized;
}

void NVxx_renderer::make_copy_box() {
    if (const char *value = test_env("NVXX_COPY_BOX"); value && std::atoi(value) == 0) return;
    copy_box_check = test_env("NVXX_COPY_BOX_CHECK") != nullptr;
    copy_box_shader = load_shader(nvxx_copy_box_spv, sizeof nvxx_copy_box_spv);
    copy_bounds_shader = load_shader(nvxx_copy_bounds_spv, sizeof nvxx_copy_bounds_spv);
    const std::array<VkDescriptorSetLayoutBinding, 4> bindings{{
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}}};
    VkDescriptorSetLayoutCreateInfo set_info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set_info.bindingCount = static_cast<u32>(bindings.size());
    set_info.pBindings = bindings.data();
    const std::array<VkDescriptorPoolSize, 3> sizes{{{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 256},
                                                     {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 256},
                                                     {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 512}}};
    VkDescriptorPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool_info.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    pool_info.maxSets = 256;
    pool_info.poolSizeCount = static_cast<u32>(sizes.size());
    pool_info.pPoolSizes = sizes.data();
    const VkDescriptorSetLayoutBinding bounds_binding{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT,
                                                      nullptr};
    VkDescriptorSetLayoutCreateInfo bounds_info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    bounds_info.bindingCount = 1;
    bounds_info.pBindings = &bounds_binding;
    if (!copy_box_shader || !copy_bounds_shader || !vertex_layout ||
        vkCreateDescriptorSetLayout(ctx->device, &set_info, nullptr, &copy_box_set_layout) != VK_SUCCESS ||
        vkCreateDescriptorSetLayout(ctx->device, &bounds_info, nullptr, &copy_bounds_set_layout) != VK_SUCCESS ||
        vkCreateDescriptorPool(ctx->device, &pool_info, nullptr, &copy_box_pool) != VK_SUCCESS)
        return;
    const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(box_push)};
    const auto make_layout = [&](std::initializer_list<VkDescriptorSetLayout> sets, VkPipelineLayout &layout) {
        VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layout_info.setLayoutCount = static_cast<u32>(sets.size());
        layout_info.pSetLayouts = sets.begin();
        layout_info.pushConstantRangeCount = 1;
        layout_info.pPushConstantRanges = &range;
        return vkCreatePipelineLayout(ctx->device, &layout_info, nullptr, &layout) == VK_SUCCESS;
    };
    if (!make_layout({copy_box_set_layout}, copy_box_layout) ||
        !make_layout({copy_bounds_set_layout, vertex_layout}, copy_bounds_layout))
        return;
    if (!ensure_buffer(copy_boxes, (copy_box_slots + 1) * 8 * sizeof(u32),
                       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, true) ||
        !copy_boxes.map)
        return;
    std::memset(copy_boxes.map, 0, copy_boxes.capacity);
    VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocate.descriptorPool = copy_box_pool;
    allocate.descriptorSetCount = 1;
    allocate.pSetLayouts = &copy_bounds_set_layout;
    if (vkAllocateDescriptorSets(ctx->device, &allocate, &copy_bounds_set) != VK_SUCCESS) {
        copy_bounds_set = VK_NULL_HANDLE;
        return;
    }
    const VkDescriptorBufferInfo boxes{copy_boxes.buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = copy_bounds_set;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write.pBufferInfo = &boxes;
    vkUpdateDescriptorSets(ctx->device, 1, &write, 0, nullptr);
    const auto make_pipeline = [&](VkShaderModule shader, VkPipelineLayout layout, VkPipeline &pipeline) {
        VkComputePipelineCreateInfo compute{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        compute.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        compute.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        compute.stage.module = shader;
        compute.stage.pName = "main";
        compute.layout = layout;
        if (vkCreateComputePipelines(ctx->device, pipeline_cache, 1, &compute, nullptr, &pipeline) != VK_SUCCESS)
            pipeline = VK_NULL_HANDLE;
        return pipeline != VK_NULL_HANDLE;
    };
    if (!make_pipeline(copy_bounds_shader, copy_bounds_layout, copy_bounds_pipeline) ||
        !make_pipeline(copy_box_shader, copy_box_layout, copy_box_pipeline)) {
        if (copy_box_pipeline) vkDestroyPipeline(ctx->device, copy_box_pipeline, nullptr);
        copy_box_pipeline = VK_NULL_HANDLE;
    }
    if (copy_box_check && copy_box_pipeline) std::fprintf(stderr, "\nNVxx_renderer: copy box check mode on\n");
}

bool NVxx_renderer::ensure_buffer(host_buffer &buffer, size_t bytes, VkBufferUsageFlags usage, bool readback,
                                  bool device) {
    if (buffer.buffer && buffer.capacity >= bytes && (buffer.map == nullptr) == device) return true;
    destroy_buffer(buffer);
    size_t capacity = 64 * 1024;
    while (capacity < bytes) capacity <<= 1;
    VkBufferCreateInfo create{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    create.size = capacity;
    create.usage = usage;
    VmaAllocationCreateInfo allocation{};
    allocation.usage = device ? VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE : VMA_MEMORY_USAGE_AUTO;
    if (!device)
        allocation.flags = (readback ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT
                                     : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT) |
                           VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocation handle{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(allocator, &create, &allocation, &buffer.buffer, &handle, &info) != VK_SUCCESS) {
        buffer = {};
        return false;
    }
    buffer.allocation = handle;
    buffer.map = info.pMappedData;
    buffer.capacity = capacity;
    return true;
}

void NVxx_renderer::destroy_buffer(host_buffer &buffer) {
    if (buffer.buffer) vmaDestroyBuffer(allocator, buffer.buffer, static_cast<VmaAllocation>(buffer.allocation));
    buffer = {};
}

void NVxx_renderer::ensure_state_buffer(size_t bytes) {
    if (state_buffer && state_capacity >= bytes) return;
    if (state_buffer)
        vmaDestroyBuffer(allocator, state_buffer,
                         static_cast<VmaAllocation>(state_allocation));
    state_capacity = 64 * 1024;
    while (state_capacity < bytes) state_capacity <<= 1;
    VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer.size = state_capacity;
    buffer.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    VmaAllocationCreateInfo allocation{};
    allocation.usage = VMA_MEMORY_USAGE_AUTO;
    allocation.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                       VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocation handle{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(allocator, &buffer, &allocation, &state_buffer,
                        &handle, &info) != VK_SUCCESS) return;
    state_allocation = handle;
    state_map = info.pMappedData;
}

static void report_unmodelled_draw(const NVxx::graphics::draw_capture_t &draw) {
    constexpr const char *area = "NVxx renderer";
    for (u32 stage = 0; stage < 4; ++stage) {
        const u32 mode = (draw.stage_program >> (stage * 5)) & 31;
        if (!mode) continue;
        if (mode == 8) report_unmodelled(area, "texture shader BRDF (stage program mode 8)");
        else if (mode > 18) report_unmodelled(area, "texture shader mode", mode);
        if (stage > 0 && mode >= 9 && mode <= 18 && ((draw.dot_rgbmapping >> ((stage - 1) * 4)) & 15) > 7)
            report_unmodelled(area, "texture shader dot-product mapping", (draw.dot_rgbmapping >> ((stage - 1) * 4)) & 15);
        const auto &tex = draw.stages[stage];
        // PASS_THROUGH (4), CLIP_PLANE (5), DOT_ZW (10) and DOT_PRODUCT (17) read no texture of their own.
        const bool reads_texture = mode != 4 && mode != 5 && mode != 10 && mode != 17;
        if ((tex.control0 & (1u << 30)) && ((tex.format >> 4) & 0xf) == 3 && reads_texture && mode != 1 && mode != 2 &&
            mode != 6 && mode != 7 && mode != 13)
            report_unmodelled(area, "volume texture read by a texture shader mode other than PROJECT, BUMPENVMAP or "
                              "DOT_STR_3D (white)", mode);
    }
    const bool lines = draw.prim >= 2 && draw.prim <= 4;
    if (!lines && draw.prim != 1 && draw.raster.line_smooth &&
        (draw.rs.front_polygon_mode == 0x1b01 || draw.rs.back_polygon_mode == 0x1b01))
        report_unmodelled(area, "line smoothing of a LINE polygon mode's edges");
}

namespace {
// SPEC_ALPHA_TEST, in params[15]: the alpha test (bits 8:0), and whether a stage has a LOD bias the shader adds, the
// blend equation is a signed one, CONTROL0's COLOR_SPACE_CONVERT turns the output into RGB, and a stage reads a linear
// texture through the nearest filter (its coordinates snapped to the card's 1/256 texel). And, for the vertex stage
// alone, whether a triangle draw's texture coordinates wrap around a cylinder (nvxx.vert NVXX_CYLINDER_WRAP).
constexpr u32 biased_bit = 1u << 9, signed_bit = 1u << 10, color_space_bit = 1u << 11, snap_bit = 1u << 12,
              wrap_bit = 1u << 13, screen_bit = 1u << 14, // screen_bit: screen_shape_draw, nvxx_stage.glsl screen_2d
              border_bit = 1u << 15, // a stage reads a cube map with a border of its own (stage_border)
              step_bit = 1u << 16,   // while shrinking, a screen-shaped draw into a small target, which may be a console_step
              fog_shift = 17,        // bits 19:17, the fog's curve (nvxx.frag fog_here)
              word_bit = 1u << 20,   // a stage reads a texture of 16-bit words (nvxx.frag word_texel)
              kernel_bit = 1u << 21; // a stage reads through a convolution filter (convolution_kernel)

// What a draw's pixels take of its fog: the curve, and for linear_abs its bias less 1 and its multiplier's sign.
struct pixel_fog {
    NVxx::fog_curve curve{};
    f32 base{}, sign{};
    bool operator==(const pixel_fog &) const = default;
};
pixel_fog pixel_fog_of(const NVxx::fixed_function_state *state) {
    if (!state || !state->fog_enable) return {};
    const NVxx::fog_curve curve = NVxx::fog_curve_of(state->fog_mode);
    if (curve != NVxx::fog_curve::linear_abs) return {curve};
    return {curve, state->fog_coefficients[0] - 1.f, std::copysign(1.f, state->fog_coefficients[1])};
}
}

NVxx_renderer::draw_state_gpu NVxx_renderer::make_state(
    const NVxx::graphics::draw_capture_t &draw, prepared_draw &prepared) {
    report_unmodelled_draw(draw);
    draw_state_gpu state{};
    state.color_icw = draw.color_icw; state.color_ocw = draw.color_ocw;
    state.alpha_icw = draw.alpha_icw; state.alpha_ocw = draw.alpha_ocw;
    state.factor0 = draw.factor0; state.factor1 = draw.factor1;
    state.params[0] = draw.combiner_control;
    state.params[1] = draw.final0; state.params[2] = draw.final1;
    state.params[3] = draw.final_factor0; state.params[4] = draw.final_factor1;
    state.params[5] = draw.stage_program; state.params[6] = draw.stage_input;
    state.params[7] = draw.shadow_func;
    state.params[8] = draw.rs.alpha_test_enable;
    state.params[9] = draw.rs.alpha_func; state.params[10] = draw.rs.alpha_ref;
    state.params[11] = effective_blend_factor(draw.rs.blend_sfactor) | effective_blend_factor(draw.rs.blend_dfactor) << 16;
    state.params[12] = (draw.rs.blend_enable ? 1u << 31 : 0u) | (draw.rs.blend_equation & 0xffff);
    state.params[13] = draw.rs.color_mask;
    state.params[14] = draw.blend_color;
    static_assert(signed_equation >> 4 == signed_bit);
    state.params[15] = (draw.rs.alpha_test_enable ? 0x100 | (draw.rs.alpha_func & 7) : 0) | (draw.rs.blend_equation & signed_equation) >> 4 |
                       (draw.rs.color_space_convert ? color_space_bit : 0);
    const pixel_fog fog = pixel_fog_of(draw.fixed_function.get());
    state.params[15] |= static_cast<u32>(fog.curve) << fog_shift;
    state.shader[5] = std::bit_cast<u32>(fog.base);
    state.shader[6] = std::bit_cast<u32>(fog.sign);
    state.shader[0] = draw.dot_rgbmapping;
    for (u32 i = 0; i < 3; ++i) state.shader[1 + i] = draw.eye_vector[i];
    state.shader[4] = draw.clip_plane_mode;
    for (u32 stage = 0; stage < 4; ++stage)
        for (u32 k = 0; k < 6; ++k) state.shader[8 + stage * 6 + k] = draw.stages[stage].bump[k];
    // Window clipping, the rectangles' inclusive pixel bounds.
    const auto &raster = draw.raster;
    const u32 width = draw.surface_state.clip_w ? draw.surface_state.clip_x + draw.surface_state.clip_w : 640;
    const u32 height = draw.surface_state.clip_h ? draw.surface_state.clip_y + draw.surface_state.clip_h : 480;
    const bool keeps_all = (raster.window_clip_horizontal[0] & 0xfff) == 0 && (raster.window_clip_vertical[0] & 0xfff) == 0 &&
                           ((raster.window_clip_horizontal[0] >> 16) & 0xfff) + 1 >= width &&
                           ((raster.window_clip_vertical[0] >> 16) & 0xfff) + 1 >= height;
    state.window[0] = raster.window_clip_type ? 2 : keeps_all ? 0 : 1;
    // In the target's pixels: a small one's copy is at the console's size (gpu_surface twin).
    const gpu_surface *clipped = state.window[0] ? get_surface(draw.surface_state) : nullptr;
    const u32 target_sixths = clipped ? clipped->sixths : render_sixths;
    const u32 across = NVxx::samples_across(draw.surface_state.format) * target_sixths;
    const u32 down = NVxx::samples_down(draw.surface_state.format) * target_sixths;
    const auto range = [](u32 bounds, u32 sixths) {
        const u32 low = bounds & 0xfff, high = ((bounds >> 16) & 0xfff) + 1;
        return std::min(scaled(low, sixths), 0xffffu) | std::min(scaled(high, sixths), 0xffffu) << 16;
    };
    for (u32 r = 0; r < 8; ++r) {
        state.window[1 + r * 2] = range(raster.window_clip_horizontal[r], across);
        state.window[2 + r * 2] = range(raster.window_clip_vertical[r], down);
    }
    // Colour keys and alpha kill (TEX_CONTROL0 bits 1:0 and 2) of the enabled stages that read a texture: a
    // program of NONE, PASS_THROUGH, CLIP_PLANE, DOT_ZW or DOT_PRODUCT fetches no texel to test.
    for (u32 stage = 0; stage < 4; ++stage) {
        const auto &tex = draw.stages[stage];
        if (!(tex.control0 & (1u << 30))) continue;
        if (const u32 tests = tex.control0 & 7) {
            const u32 program = draw.stage_program >> (stage * 5) & 31;
            if (program != 0 && program != 4 && program != 5 && program != 10 && program != 17)
                state.window[17] |= tests << (stage * 4);
        }
        const u32 color = (tex.format >> 8) & 0xff;
        // A stage read through the nearest filter picks its texel in the shader (nearest_texel): a coordinate an
        // interpolation leaves a hair either side of a texel edge the card's 1/256 steps land on, and a host sampler's
        // own tie at an edge, would pick another (issue 22: NVIDIA's text and UI). get_texture marks the stage.
        if (nearest_reads(tex)) state.params[15] |= snap_bit;
        if (convolution_kernel(tex)) [[unlikely]] state.params[15] |= kernel_bit;
        else if ((tex.filter >> 24 & 0xf) == 4 || (tex.filter >> 16 & 0x3f) == 7) [[unlikely]]
            report_unmodelled("NVxx renderer", "a convolution filter on a texture other than a plain 2D one of unsigned bytes, in "
                                               "one of MIN and MAG alone, or with a kernel not known (FILTER): read bilinear", tex.filter);
        if (NVxx::texture_words(color)) state.params[15] |= word_bit;
        // Above 1x, a textured draw in the screen's own pixels reads as the card does (nvxx_stage.glsl screen_2d), in
        // pipelines of its own so no other draw carries the work; only where a stage could use it, a texture without
        // mipmap reads.
        if (!prepared.screen_shape && render_sixths != scale_one &&
            !(((tex.filter >> 16) & 0x3f) >= 3 && ((tex.format >> 16) & 0xf) > 1)) {
            std::array<f32, 4> spans;
            const auto &into = draw.surface_state;
            if (screen_shape_draw(draw) ||
                (shrinking() && tiny_size(NVxx::surface_width(into), NVxx::surface_height(into), into.zeta_offset) &&
                 flat_pass(draw, spans)))
                prepared.screen_shape = true;
        }
        state.color_key[stage] = raster.color_key[stage];
        state.color_key[4 + stage] = color == 0x03 || color == 0x07 || color == 0x1c || color == 0x1e ? 0x00ffffffu : ~0u;
        // CLAMP_TO_BORDER (address mode 4) to BORDER_COLOR (BORDER_SOURCE, format bit 3, set).
        const u32 axes = ((tex.address & 0xf) == 4 ? 1u : 0u) | ((tex.address >> 8 & 0xf) == 4 ? 2u : 0u) |
                         (((tex.format >> 4) & 0xf) == 3 && (tex.address >> 16 & 0xf) == 4 ? 8u : 0u);
        // SET_TEXTURE_ADDRESS bits 4, 12, 20 and 24 wrap the stage's s, t, r and q coordinates around a cylinder: across
        // a triangle each goes from vertex to vertex the short way round the texture, under a half, so 0.98 to 0.09
        // passes 1.0, not the other 0.89 back (Yager's water: its program wraps the coordinates into 0..1 at each
        // vertex, and each column of the grid where they did read the whole texture squeezed across it, a seam:
        // issue 85). The draw goes alone and unindexed, through pipelines of its own whose vertex stage reads each
        // triangle's first corner (nvxx.vert NVXX_CYLINDER_WRAP).
        if ((tex.address & 0x01101010u) && prepared.assembly == topology::triangles) [[unlikely]] {
            const u32 a = tex.address;
            prepared.wrap |= static_cast<u16>(((a >> 4 & 1) | (a >> 11 & 2) | (a >> 18 & 4) | (a >> 21 & 8)) << (stage * 4));
            prepared.alone = true;
            state.params[15] |= wrap_bit;
            batch.wraps = true;
        }
        if (!(tex.format & 8) && !NVxx::linear_format(color)) [[unlikely]] {
            if (tex.format & 4) state.params[15] |= border_bit;
            else report_unmodelled("NVxx renderer", "a 2D or 3D texture with a border of its own (BORDER_SOURCE 0): read as if without");
            if ((tex.format >> 16 & 0xf) > 1)
                report_unmodelled("NVxx renderer", "mipmaps of a texture with a border of its own (BORDER_SOURCE 0): the first level alone");
        } else if (axes && !(tex.format & 8))
            report_unmodelled("NVxx renderer", "a linear texture's border from its own texels (BORDER_SOURCE 0)");
        else if (axes && custom_border(tex.border_color)) {
            state.border[stage] = tex.border_color;
            state.border[4 + stage] = axes | ((tex.filter >> 24 & 0xf) != 1 ? 4u : 0u);
        }
    }
    if (prepared.screen_shape) {
        state.params[15] |= screen_bit;
        const auto &into = draw.surface_state;
        if (shrinking() && tiny_size(NVxx::surface_width(into), NVxx::surface_height(into), into.zeta_offset)) [[unlikely]]
            state.params[15] |= step_bit;
    }
    return state;
}

// FILTER's LOD bias on a device whose samplers have none.
void NVxx_renderer::add_lod_biases(draw_state_gpu &state, const NVxx::graphics::draw_capture_t &draw) {
    const auto &stages = draw.stages;
    if (!((stages[0].filter | stages[1].filter | stages[2].filter | stages[3].filter) & 0x1fff)) return;
    for (u32 stage = 0; stage < 4; ++stage) {
        if (!(stages[stage].control0 & (1u << 30))) continue;
        state.window[18 + stage / 2] |= (static_cast<u32>(NVxx::lod_bias_of(stages[stage])) & 0xffff) << (stage % 2 * 16);
    }
    if (state.window[18] | state.window[19]) state.params[15] |= biased_bit;
}

// Above 1x a draw's pixels are smaller than the console's, and a texture's level of detail, from its texels a pixel,
// comes out lower by log2 of the scale. A swizzled target is a texture, its pixels the console's texels: there a
// mipmapped stage reading memory, whose texels are the console's, takes the level the console does (Yager draws its
// water's height map level by level from a mipmapped memory texture, each level from the one of its size; above 1x
// each read a larger one, and the normal map made from them changed strength from level to level, a seam across the
// water at each change: issue 85). A stage reading a target's image needs none, the image is at the scale too.
// A pass over the draws of a batch that draws into a swizzled target, so no other draw pays for it. Where the device's
// samplers have an LOD bias the stage's sampler carries it with FILTER's (draw), and the draw keeps the pipeline it
// has at 1x; else the shader adds it with FILTER's (add_lod_biases), in the biased pipelines built at the start.
void NVxx_renderer::add_scale_lod_biases(const NVxx::render_batch &work, std::vector<draw_state_gpu> &states,
                                         std::vector<prepared_draw> &draws, i32 scale_bias) {
    static bool said = false;
    size_t next = 0;
    for (size_t i = 0; i < work.commands.size() && next < draws.size(); ++i) {
        const auto *draw = std::get_if<NVxx::graphics::draw_capture_t>(&work.commands[i]);
        if (!draw || draws[next].command != draw) continue;
        prepared_draw &prepared = draws[next++];
        if (draw->surface_state.type != 2) continue;
        const u8 sampled = work.sampled_targets.empty() ? 0xff : work.sampled_targets[i];
        u8 stages = 0;
        for (u32 stage = 0; stage < 4; ++stage) {
            const auto &read = draw->stages[stage];
            const u32 minify = read.filter >> 16 & 0x3f;
            if (!(read.control0 & (1u << 30)) || ((sampled >> stage) & 1) || minify < 3 || minify > 6 ||
                NVxx::depth_texture_bits((read.format >> 8) & 0xff) || NVxx::layout_of(read).levels < 2)
                continue;
            stages |= static_cast<u8>(1u << stage);
            if (ctx->sampler_lod_bias) continue;
            draw_state_gpu &state = states[prepared.state_index];
            u32 &word = state.window[18 + stage / 2];
            const u32 shift = stage % 2 * 16;
            word = (word & ~(0xffffu << shift)) | (static_cast<u32>(NVxx::lod_bias_of(read) + scale_bias) & 0xffff) << shift;
            state.params[15] |= biased_bit;
        }
        if (!stages) continue;
        prepared.scaled_stages = stages; // the sampler's bias where it has one, else the state's (Draw both undoes either)
        if (!said) {
            said = true;
            std::fprintf(stderr, "\nNVxx_renderer: above 1x, memory textures drawn into swizzled targets take the console's "
                                 "level of detail, in %s", ctx->sampler_lod_bias ? "their samplers" : "the shader");
        }
    }
}

void NVxx_renderer::set_depth(draw_push &push, const NVxx::graphics::draw_capture_t &draw,
                              const NVxx::graphics::render_state_t &state, VkCommandBuffer command) {
    const f32 scale = push.depth_scale;
    push.depth_rcp = 1.f / scale;
    const auto as_float = [](u32 bits) { f32 value; std::memcpy(&value, &bits, 4); return value; };
    // The polygon offset: a factor of the face's depth slope plus a bias in those units;
    // the slope is per pixel.
    const bool offset = offset_enabled(state);
    const f32 factor = offset ? as_float(draw.offset_factor) * static_cast<f32>(render_sixths) / static_cast<f32>(scale_one) : 0.f;
    push.depth_bias = offset ? as_float(draw.offset_bias) / scale : 0.f;
    push.depth_factor = writes_depth(state) ? factor : 0.f;
    const f32 slope = writes_depth(state) ? 0.f : factor;
    if (!in_pass.known || std::memcmp(&in_pass.bias_slope, &slope, sizeof slope)) {
        vkCmdSetDepthBias(command, 0.f, 0.f, slope);
        in_pass.bias_slope = slope;
    }
    // The clip range: clamped into, or culled outside.
    const f32 low = as_float(draw.clip_min), high = as_float(draw.clip_max);
    if (state.depth_clamp == 1) {
        push.clip_min = std::clamp(low / scale, 0.f, 1.f);
        push.clip_max = std::clamp(high / scale, 0.f, 1.f);
        push.flags = 2;
    } else {
        // Culled a unit past either end, or a part in 2^20 of it, 16 units at the end of 24 bits: the card's own w-buffer
        // keeps to about that (probe v40), and a host's rounding carries a depth drawn on the last unit a few past it (2002
        // FIFA World Cup's menus by w, The Cat in the Hat's clouds by z).
        // A w is finer than a unit: Group S Challenge's range is 0.64 to 512.
        const auto slack = [&](f32 end) { return std::max(state.w_buffer ? 0.f : 1.f, end * 0x1p-20f); };
        push.clip_min = (low - slack(low)) / scale;
        push.clip_max = (high + slack(high)) / scale;
        push.flags = state.w_buffer || state.depth_clamp == 2 || low > 0.f || high < scale ? 1u : 0u;
    }
    if (state.w_buffer) push.flags |= 4u;
    push.flags |= through_w;
    // By the pixel's own z, unless the clip range reaches past the buffer, where depth is kept and clamped.
    if ((range_by_pixel || (w_past_far && state.w_buffer)) && state.depth_clamp == 2 && !clip_past_buffer(draw)) push.flags |= 0x400000u;
}

NVxx_renderer::fragment_words NVxx_renderer::fragment_words_of(const draw_state_gpu &state) {
    fragment_words fragment{};
    auto &w = fragment.words;
    w[0] = state.params[0];
    w[1] = state.params[1];
    w[2] = state.params[2];
    const u32 stages = std::min(state.params[0] & 0xff, 8u);
    for (u32 stage = 0; stage < stages; ++stage) {
        w[3 + stage] = state.color_icw[stage];
        w[11 + stage] = state.color_ocw[stage];
        w[19 + stage] = state.alpha_icw[stage];
        w[27 + stage] = state.alpha_ocw[stage];
    }
    w[35] = state.params[5];
    w[36] = state.params[6];
    w[37] = state.shader[0];
    w[38] = state.params[7] & 7;
    w[39] = state.shader[4];
    w[40] = state.window[17];
    w[41] = state.params[15];
    w[42] = state.window[0];
    return fragment;
}

// A shader that reads the pixel draws its fragments in order, each after the one before it at
// that pixel.
bool NVxx_renderer::blends_in_shader(NVxx::target_blend target, bool blender) const {
    return shader_blends() && (target == NVxx::target_blend::pixel || (target == NVxx::target_blend::none && !blender));
}

colour_write NVxx_renderer::writing_of(const NVxx::graphics::render_state_t &state, NVxx::target_blend target,
                                       bool blender) const {
    if (!blends_in_shader(target, blender)) return colour_write::written;
    return state.color_mask & 0x01010101u ? colour_write::read : colour_write::none;
}

// The fragment shader: plain or blending into the target, each without and with its own depth, and with a
// w-buffer's from the triangle's plane (4 on) where w_plane.
u32 NVxx_renderer::fragment_variant(const NVxx::graphics::render_state_t &state, NVxx::target_blend blend) const {
    return (blend != NVxx::target_blend::none ? 2 : 0) + (writes_depth(state) ? 1 : 0) + (plane_depth(state) ? 4 : 0);
}

// A draw whose BEGINs are all triangle strips.
static bool strips_only(const NVxx::graphics::draw_capture_t &command) {
    if (command.parts.empty()) return command.prim == 6;
    return std::all_of(command.parts.begin(), command.parts.end(), [](const auto &part) { return part.prim == 6; });
}

u64 NVxx_renderer::generic_key(const NVxx::graphics::render_state_t &state, topology assembly,
                               NVxx::target_blend blend, bool blender) const {
    if (ctx->dynamic_raster && ctx->dynamic_blend)
        return 0x6e767800000000ull | static_cast<u64>(fragment_variant(state, blend)) << 8 |
               static_cast<u64>(assembly == topology::line_quads ? topology::triangles : assembly);
    const bool shader_blending = blends_in_shader(blend, blender);
    return hash_render_state(state, ctx->dynamic_raster, ctx->dynamic_polygon, shader_blending, writing_of(state, blend, blender)) ^
           (static_cast<u64>(assembly) * 0x9e3779b97f4a7c15ull) ^ (shader_blending ? 0 : static_cast<u64>(blend) * 0xc2b2ae3d27d4eb4full) ^
           (plane_depth(state) ? 0x5851f42d4c957f2dull : 0);
}

// Adreno has no dynamic rasteriser state, and the first build of each fragment variant and topology
// is the slow one on the Quest's Adreno.
struct NVxx_renderer::generic_prebuild {
    struct job {
        NVxx::graphics::render_state_t state;
        topology assembly;
        NVxx::target_blend blend;
        VkPipeline pipeline;
        u32 features; // get_generic_pipeline's
    };
    NVxx_renderer *self{};
    std::vector<job> jobs;
    std::atomic<size_t> next{0};
    std::atomic<u32> built{0};
    std::vector<pthread_t> threads;
    std::chrono::steady_clock::time_point started;
    bool joined{}, adopted{};
    void join() {
        if (joined) return;
        for (pthread_t thread : threads) pthread_join(thread, nullptr);
        joined = true;
    }

    void add_dual();
    ~generic_prebuild() { join(); }
};

NVxx_renderer::NVxx_renderer() = default;
NVxx_renderer::~NVxx_renderer() = default;
NVxx_renderer &NVxx_renderer::operator=(NVxx_renderer &&) noexcept = default;

// Every generic pipeline of a GPU that sets no blend while drawing: uber_state's kinds, each without and with its own depth.
void NVxx_renderer::generic_prebuild::add_dual() {
    struct kind { u32 equation, source, factor, mask = every_channel; };
    static constexpr kind kinds[] = {
        {0x8006, 1, by_shader}, // most draws'
        {0x800b, 1, by_shader}, {0x800a, 1, by_shader}, {0x8007, 1, 1}, {0x8008, 1, 1},
        {0x8006, 0x0304, by_shader}, {0x8006, 0x0305, by_shader}, {0x8006, 0x0306, by_shader}, {0x8006, 0x0307, by_shader},
        {0x8006, 0x0308, by_shader},
        {0x8006, 1, 0x0304}, {0x8006, 1, 0x0305}, {0x8006, 1, 0x0306}, {0x8006, 1, 0x0307},
        {0x800b, 1, 0x0304}, {0x800b, 1, 0x0305},
        {0x8006, 0x0304, 0x0305}, {0x8006, 0x0305, 0x0304}, {0x8006, 0x0304, 0x0305, 0x00010101u}, {0x8006, 0x0305, 0x0304, 0x00010101u},
    };
    const auto add = [&](const kind &blend, topology assembly, u32 depth, u32 features = 0, u32 polygon = 0x1b02,
                         NVxx::target_blend target = NVxx::target_blend::none) {
        NVxx::graphics::render_state_t state{};
        state.blend_enable = 1;
        state.blend_equation = blend.equation, state.blend_sfactor = blend.source, state.blend_dfactor = blend.factor;
        state.color_mask = blend.mask;
        state.w_buffer = depth;
        state.front_polygon_mode = state.back_polygon_mode = polygon;
        // (as get_generic_pipeline asks for it)
        jobs.push_back({uber_state(state, target, false), assembly, target, {}, features});
    };
    for (u32 depth : {0u, 1u}) {
        for (const kind &blend : kinds) add(blend, topology::triangles, depth);
        for (const kind &blend : {kinds[0], kind{0x8006, 0x0306, by_shader}}) add(blend, topology::triangles, depth, wrap_bit);
        for (topology assembly : {topology::points, topology::lines}) add(kinds[0], assembly, depth);
        for (u32 polygon : {0x1b00u, 0x1b01u}) add(kinds[0], topology::triangles, depth, 0, polygon);
        if (self->uber_shaders[2])
            for (NVxx::target_blend target : {NVxx::target_blend::one, NVxx::target_blend::dst_alpha})
                add(kinds[0], topology::triangles, depth, 0, 0x1b02, target);
    }
}

void NVxx_renderer::prebuild_generic() {
    if (fixed) return;
    const bool ubers = uber_shaders[0];
    // Without the dynamic state a generic pipeline draws with the one blend, depth and cull state it was built with, and these
    // with none a game's draws have: they build their own (get_pipeline).
    if (specializing && ubers && !dual_shaders[0] && !ctx->dynamic_blend) {
        queue_shader_pack();
        return;
    }
    prebuild = std::make_unique<generic_prebuild>();
    auto &work = *prebuild;
    work.self = this;
    if (dual_shaders[0]) work.add_dual();
    else
    for (topology assembly : {topology::triangles, topology::points, topology::lines})
        for (u32 variant = 0; variant < 4; ++variant) {
            const bool blending = variant >= 2;
            if (blending && (!blend_fragment_shader || !blend_depth_fragment_shader)) continue;
            NVxx::graphics::render_state_t state{};
            state.w_buffer = variant & 1;
            // The triangle draws with cylinder-wrapped coordinates have pipelines of their own (nvxx.vert
            // NVXX_CYLINDER_WRAP).
            // So do the draws with a stage whose nearest texel the shader picks (nearest_reads).
            for (u32 features : {0u, wrap_bit, snap_bit}) {
                if (features == wrap_bit && assembly != topology::triangles) continue;
                if (features == snap_bit && ubers) continue; // the uber shaders' own
                work.jobs.push_back({state, assembly, blending ? NVxx::target_blend::one : NVxx::target_blend::none, {}, features});
                // With the plane a w-buffer's pipelines are their own, apart from the other draws writing their depth.
                if (w_plane && (variant & 1)) {
                    NVxx::graphics::render_state_t depth = state;
                    depth.w_buffer = 0;
                    depth.depth_replace = 1;
                    work.jobs.push_back({depth, assembly, blending ? NVxx::target_blend::one : NVxx::target_blend::none, {}, features});
                }
            }
        }
    work.started = std::chrono::steady_clock::now();
    const auto worker = [](void *opaque) -> void * {
        auto &w = *static_cast<generic_prebuild *>(opaque);
        for (size_t n; (n = w.next.fetch_add(1)) < w.jobs.size();) {
            auto &j = w.jobs[n];
            j.pipeline = w.self->build_pipeline(j.state, j.assembly, nullptr, j.blend, false, j.features);
            // The shader pack's pipelines once the machine can start.
            if (w.built.fetch_add(1, std::memory_order_release) + 1 < w.jobs.size()) continue;
            w.self->queue_shader_pack();
            w.self->save_pipeline_cache();
        }
        return nullptr;
    };
    // The drivers' compilers want deep stacks.
    const u32 count = std::clamp<u32>(static_cast<u32>(WorkPool::physical_cores()), 1, static_cast<u32>(work.jobs.size()));
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, static_cast<size_t>(16) << 20);
    for (u32 n = 0; n < count; ++n) {
        pthread_t thread;
        if (pthread_create(&thread, &attributes, worker, &work) == 0) work.threads.push_back(thread);
    }
    pthread_attr_destroy(&attributes);
    if (work.threads.empty()) worker(&work);
    if (work.jobs.empty()) queue_shader_pack(); // (no last job to queue it: the machine waits for the pack)
}

u32 NVxx_renderer::prebuild_progress(u32 &total) const {
    total = 0;
    u32 built = 0;
    if (prebuild) {
        total += static_cast<u32>(prebuild->jobs.size());
        built += prebuild->built.load(std::memory_order_acquire);
    }
    if (fixed) {
        total += fixed->counted;
        built += fixed->finished.load(std::memory_order_relaxed);
    }
    // The game's shader pack, queued when the last of those is built (queue_shader_pack).
    std::lock_guard guard(compiler->lock);
    if (compiler->preload_total && (compiler->preloading || prebuild || fixed)) {
        total += static_cast<u32>(compiler->preload_total);
        if (compiler->preloading)
            built += static_cast<u32>(compiler->preload_total - std::min(compiler->preload_left, compiler->preload_total));
    }
    return built;
}

void NVxx_renderer::adopt_prebuild() {
    if (!prebuild || prebuild->adopted) return;
    prebuild->join();
    u32 built = 0;
    for (const auto &j : prebuild->jobs)
        if (j.pipeline) {
            pipelines.emplace(generic_place(j.state, j.assembly, j.blend, j.features), j.pipeline);
            ++built;
        }
    prebuild->adopted = true;
    if (console_diagnostics)
        std::fprintf(stderr, "[nvxx] %u generic pipelines built while the machine started (%u threads, %.1f ms)\n",
                     built, static_cast<u32>(prebuild->threads.size()),
                     std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - prebuild->started).count());
}

VkPipeline NVxx_renderer::get_pipeline(const NVxx::graphics::render_state_t &state, topology assembly,
                                       const fragment_words *fragment, NVxx::target_blend blend, bool *reads,
                                       bool blender) {
    const u32 features = fragment ? fragment->words[41] & (biased_bit | snap_bit | wrap_bit) : 0;
    if (fragment && specializing) {
        const specialized_key wanted{generic_key(state, assembly, blend, blender), *fragment};
        auto found = specialized.find(wanted);
        if (found == specialized.end()) {
            // Its own, built here, where the generic one it would draw with meanwhile is not built either: without the dynamic
            // state (Intel's older GPUs) each new blend, depth or cull state has a generic one of its own, 3 s there with the
            // draw waiting, 17 of them in Nickelodeon Party Blast's first minute. A draw's own is cut to what it uses.
            bool here = !fixed && ctx->props.vendorID != 0x5143 && !generic_built(state, assembly, blend, features);
            std::vector<pipeline_compiler::job> jobs;
            {
                std::lock_guard guard(compiler->lock);
                for (auto &[done, pipeline] : compiler->built) specialized.emplace(done, pipeline);
                compiler->built.clear();
                found = specialized.find(wanted);
                if (found == specialized.end() && compiler->asked.insert(wanted).second) {
                    pipeline_compiler::job own{wanted, state, assembly, {}, blend, blender};
                    if (!here) enqueue_compile(std::move(own));
                    else {
                        jobs.push_back(std::move(own));
                        look_ahead(jobs);
                        if (!shader_pack_path.empty())
                            for (const auto &job : jobs) note_in_pack(job, pipeline_compiler::draws);
                    }
                } else here = false;
            }
            if (here) {
                build_own(jobs);
                found = specialized.find(wanted);
            }
        }
        if (found != specialized.end() && found->second) {
            if (reads) *reads = blends_in_shader(blend, blender);
            return found->second;
        }
    }
    if (reads) *reads = blends_in_shader(blend);
    return get_generic_pipeline(state, assembly, blend, features);
}

// The draws to come in the batch being recorded that lack both pipelines too, for build_own to build with the one waited for: a
// new scene brings a dozen at once (Halo 2's menu, 12 of 0.3 s each on an Intel UHD). What a draw's own passes would change of
// its state is left to it (record_draw). The caller holds compiler->lock.
void NVxx_renderer::look_ahead(std::vector<pipeline_compiler::job> &jobs) {
    if (!recording.draws || shader_blends()) return;
    constexpr size_t most = 64;
    for (size_t n = *recording.next; n < recording.draws->size() && jobs.size() < most; ++n) {
        const prepared_draw &draw = (*recording.draws)[n];
        if (!draw.command || draw.back_records) continue;
        NVxx::graphics::render_state_t state = draw.command->rs;
        if ((state.blend_equation & signed_equation) || (shows_both_faces(state) && state.front_polygon_mode != state.back_polygon_mode))
            continue;
        if (!state.depth_clamp && (((range_by_pixel || (w_past_far && state.w_buffer)) && draw.assembly != topology::line_quads) || clip_past_buffer(*draw.command)))
            state.depth_clamp = 2;
        const fragment_words fragment = fragment_words_of((*recording.states)[draw.state_index]);
        const specialized_key key{generic_key(state, draw.assembly, NVxx::target_blend::none, true), fragment};
        if (specialized.contains(key) || compiler->asked.contains(key) ||
            generic_built(state, draw.assembly, NVxx::target_blend::none, fragment.words[41] & (biased_bit | snap_bit | wrap_bit)))
            continue;
        compiler->asked.insert(key);
        jobs.push_back({key, state, draw.assembly, {}, NVxx::target_blend::none, true});
    }
}

// Draws' own pipelines, built side by side while the draw waits.
void NVxx_renderer::build_own(const std::vector<pipeline_compiler::job> &jobs) {
    const timed_ns building{own_pipeline_ns};
    own_pipeline_count.add(jobs.size());
    struct shared_work {
        NVxx_renderer *self;
        const std::vector<pipeline_compiler::job> &jobs;
        std::vector<VkPipeline> made;
        std::atomic<size_t> next{0};
        void run() {
            for (size_t n; (n = next.fetch_add(1)) < jobs.size();)
                made[n] = self->build_pipeline(jobs[n].state, jobs[n].assembly, &jobs[n].key.fragment, jobs[n].blend, jobs[n].blender, 0);
        }
    } work{this, jobs, std::vector<VkPipeline>(jobs.size())};
    std::vector<pthread_t> threads;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, static_cast<size_t>(16) << 20); // the drivers' compilers want deep stacks
    const size_t helpers = std::min<size_t>(jobs.size(), static_cast<size_t>(std::max(WorkPool::physical_cores(), 1))) - 1;
    for (size_t n = 0; n < helpers; ++n) {
        pthread_t thread;
        if (pthread_create(&thread, &attributes, [](void *of) -> void * { static_cast<shared_work *>(of)->run(); return nullptr; }, &work) == 0)
            threads.push_back(thread);
    }
    pthread_attr_destroy(&attributes);
    work.run();
    for (pthread_t thread : threads) pthread_join(thread, nullptr);
    for (size_t n = 0; n < jobs.size(); ++n) specialized.emplace(jobs[n].key, work.made[n]);
}

// What the generic pipeline that serves a draw is built from: the uber shaders take the draw's features from its state, all but
// the vertex stage's (wrap_bit).
NVxx_renderer::generic_form NVxx_renderer::generic_form_of(const NVxx::graphics::render_state_t &state, topology assembly,
                                                           NVxx::target_blend blend, u32 features) const {
    generic_form form{state, assembly, features};
    if (shader_blends() || !uber_shaders[0]) return form;
    form.features &= wrap_bit;
    form.state.color_space_convert = 0;
    if (dual_shaders[0]) {
        form.state = uber_state(state, blend, assembly == topology::line_quads);
        if (assembly == topology::line_quads) form.assembly = topology::triangles;
    } else if (ctx->dynamic_blend) form.state.blend_equation &= ~signed_equation;
    return form;
}

u64 NVxx_renderer::generic_place(const NVxx::graphics::render_state_t &drawn, topology drawn_as, NVxx::target_blend blend,
                                 u32 drawn_features) const {
    const auto [state, assembly, features] = generic_form_of(drawn, drawn_as, blend, drawn_features);
    return generic_key(state, assembly, blend) ^
           static_cast<u64>((state.blend_equation & signed_equation) | features |
                            (state.color_space_convert ? color_space_bit : 0)) << 16;
}

bool NVxx_renderer::generic_built(const NVxx::graphics::render_state_t &state, topology assembly, NVxx::target_blend blend,
                                  u32 features) {
    adopt_prebuild();
    return pipelines.contains(generic_place(state, assembly, blend, features));
}

VkPipeline NVxx_renderer::get_generic_pipeline(const NVxx::graphics::render_state_t &state, topology assembly,
                                               NVxx::target_blend blend, u32 features) {
    const bool biased = features & biased_bit;
    adopt_prebuild();
    if (fixed)
        return fixed_pipeline(fixed_index(state, assembly, writing_of(state, blend), biased, features & wrap_bit,
                                          features & snap_bit));
    const u64 key = generic_place(state, assembly, blend, features);
    if (const auto found = pipelines.find(key); found != pipelines.end()) return found->second;
    const timed_ns building{generic_pipeline_ns};
    generic_pipeline_count.add(1);
    const generic_form form = generic_form_of(state, assembly, blend, features);
    // None is to be built during play: a kind the startup set lacks says so, once each.
    if (console_diagnostics && prebuild)
        std::fprintf(stderr, "[nvxx] not among the pipelines built at the start: topology %u target %u features %x blend %u %x %x %x mask %08x "
                             "depth %u clamp %u polygon %x signed %u movie %u\n",
                     static_cast<u32>(form.assembly), static_cast<u32>(blend), form.features, form.state.blend_enable, form.state.blend_sfactor,
                     form.state.blend_dfactor, form.state.blend_equation, form.state.color_mask, writes_depth(form.state), form.state.depth_clamp,
                     form.state.front_polygon_mode, (state.blend_equation & signed_equation) != 0, state.color_space_convert);
    const VkPipeline generic = build_pipeline(form.state, form.assembly, nullptr, blend, false, form.features);
    if (generic) pipelines.emplace(key, generic);
    return generic;
}

u32 NVxx_renderer::fixed_index(const NVxx::graphics::render_state_t &state, topology assembly,
                               colour_write writing, bool biased, bool wrap, bool snap) const {
    if (assembly == topology::line_quads) assembly = topology::triangles;
    return (((static_cast<u32>(assembly) * 2 + static_cast<u32>(writing != colour_write::none)) * 2 + static_cast<u32>(writes_depth(state))) * 2 +
            static_cast<u32>((state.blend_equation & signed_equation) != 0)) * 2 + static_cast<u32>(biased) +
           (wrap ? fixed_set::quarter : 0) + (snap ? 2 * fixed_set::quarter : 0);
}

VkPipeline NVxx_renderer::fixed_pipeline(u32 index) {
    fixed_set &set = *fixed;
    if (set.progress[index].load(std::memory_order_acquire) == fixed_set::built) return set.pipelines[index];
    const timed_ns waiting{generic_pipeline_ns};
    generic_pipeline_count.add(1);
    u8 expected = fixed_set::waiting;
    if (set.progress[index].compare_exchange_strong(expected, fixed_set::building)) build_fixed(index);
    std::unique_lock lock(set.lock);
    set.done.wait(lock, [&] { return set.progress[index].load(std::memory_order_acquire) == fixed_set::built; });
    return set.pipelines[index];
}

void NVxx_renderer::build_fixed(u32 index) {
    fixed_set &set = *fixed;
    NVxx::graphics::render_state_t state{};
    state.color_mask = (index >> 3) & 1 ? 0x01010101u : 0;
    // A pipeline writing its own depth serves every draw that does; with the plane, a w-buffer's, which
    // the others' depth leaves alone (nvxx.frag pixel_w).
    if (w_plane) state.w_buffer = (index >> 2) & 1;
    else state.depth_replace = (index >> 2) & 1;
    state.blend_equation = (index >> 1) & 1 ? 0xf005 : 0x8006;
    const u32 wrap = (index / fixed_set::quarter) & 1 ? wrap_bit : 0, snap = index >= 2 * fixed_set::quarter ? snap_bit : 0;
    const VkPipeline pipeline = build_pipeline(state, static_cast<topology>(index % fixed_set::quarter / 16), nullptr,
                                               NVxx::target_blend::none, false, (index & 1 ? biased_bit : 0) | wrap | snap);
    {
        std::lock_guard guard(set.lock);
        set.pipelines[index] = pipeline;
        set.progress[index].store(fixed_set::built, std::memory_order_release);
    }
    set.done.notify_all();
    if (!(index & 3) && set.finished.fetch_add(1, std::memory_order_relaxed) + 1 == set.counted) {
        std::fprintf(stderr, "\nNVxx_renderer: %u fixed pipelines built in %.0f ms", set.counted,
                     std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - set.started).count());
        warm_transforms();
        queue_shader_pack();
    }
}

void NVxx_renderer::warm_transforms() {
    if (!specializing || !transform_specialized_shaders[0]) return;
    std::lock_guard guard(compiler->lock);
    std::vector<u32> empty{0};
    if (compiler->asked_transforms.insert(empty).second) enqueue_compile({{}, {}, {}, std::move(empty)});
}

// Stacks are large for the shader translator's recursion.
void NVxx_renderer::start_fixed() {
    fixed = std::make_unique<fixed_set>();
    fixed->started = std::chrono::steady_clock::now();
    for (topology assembly : {topology::triangles, topology::lines, topology::points})
        for (u32 colour : {1u, 0u})
            for (u32 depth = 0; depth < 2; ++depth)
                fixed->order.push_back(((static_cast<u32>(assembly) * 2 + colour) * 2 + depth) * 4);
    // The triangle draws with cylinder-wrapped coordinates have pipelines of their own (nvxx.vert NVXX_CYLINDER_WRAP).
    for (u32 colour : {1u, 0u})
        for (u32 depth = 0; depth < 2; ++depth)
            fixed->order.push_back(fixed_set::quarter + ((static_cast<u32>(topology::triangles) * 2 + colour) * 2 + depth) * 4);
    // So do the draws with a stage whose nearest texel the shader picks (nearest_reads: text and interfaces).
    for (topology assembly : {topology::triangles, topology::lines, topology::points})
        for (u32 colour : {1u, 0u})
            for (u32 depth = 0; depth < 2; ++depth)
                fixed->order.push_back(2 * fixed_set::quarter + ((static_cast<u32>(assembly) * 2 + colour) * 2 + depth) * 4);
    fixed->counted = static_cast<u32>(fixed->order.size());
    if (!ctx->sampler_lod_bias)
        for (u32 i = 0; i < fixed->counted; ++i) fixed->order.push_back(fixed->order[i] + 1);
    const u32 threads = std::clamp<u32>(static_cast<u32>(WorkPool::physical_cores()), 1, 4);
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, static_cast<size_t>(16) << 20);
    for (u32 i = 0; i < threads; ++i) {
        pthread_t thread{};
        if (pthread_create(&thread, &attributes, [](void *self) -> void * {
#if defined(__APPLE__)
                pthread_setname_np("nvxx-fixed");
#elif !defined(_WIN32)
                pthread_setname_np(pthread_self(), "nvxx-fixed");
#endif
                auto *renderer = static_cast<NVxx_renderer *>(self);
                fixed_set &set = *renderer->fixed;
                for (u32 index : set.order) {
                    if (set.stopping.load(std::memory_order_relaxed)) break;
                    u8 expected = fixed_set::waiting;
                    if (set.progress[index].compare_exchange_strong(expected, fixed_set::building))
                        renderer->build_fixed(index);
                }
                return nullptr;
            }, this) == 0)
            fixed->threads.push_back(thread);
    }
    pthread_attr_destroy(&attributes);
}

void NVxx_renderer::stop_fixed() {
    if (!fixed) return;
    fixed->stopping.store(true, std::memory_order_relaxed);
    for (pthread_t thread : fixed->threads) pthread_join(thread, nullptr);
    for (VkPipeline pipeline : fixed->pipelines)
        if (pipeline) vkDestroyPipeline(ctx->device, pipeline, nullptr);
    fixed.reset();
}

// The caller holds compiler->lock.
void NVxx_renderer::start_compiling(pipeline_compiler::kind kind) {
    if (compiler->started[kind]) return;
    static void *(*const entries[2])(void *) = {
        [](void *self) -> void * {
            static_cast<NVxx_renderer *>(self)->compile_specialized(pipeline_compiler::draws);
            return nullptr;
        },
        [](void *self) -> void * {
            static_cast<NVxx_renderer *>(self)->compile_specialized(pipeline_compiler::transforms);
            return nullptr;
        }};
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, static_cast<size_t>(16) << 20);
    compiler->started[kind] = pthread_create(&compiler->threads[kind], &attributes, entries[kind], this) == 0;
    pthread_attr_destroy(&attributes);
}

void NVxx_renderer::enqueue_compile(pipeline_compiler::job &&job) {
    const auto kind = job.program.empty() ? pipeline_compiler::draws : pipeline_compiler::transforms;
    if (!shader_pack_path.empty()) note_in_pack(job, kind);
    compiler->jobs[kind].push_back(std::move(job));
    start_compiling(kind);
    compiler->wake[kind].notify_one();
}

// A draw's own job goes before the shader pack's.
// One of the threads that build the shader pack's pipelines beside compile_specialized's two, before the machine starts.
void NVxx_renderer::help_shader_pack() {
#if defined(__APPLE__)
    pthread_setname_np("nvxx-pack");
#elif !defined(_WIN32)
    pthread_setname_np(pthread_self(), "nvxx-pack");
#endif
    std::unique_lock lock(compiler->lock);
    while (!compiler->stopping) {
        const bool draws_left = !compiler->preload[pipeline_compiler::draws].empty();
        if (!draws_left && compiler->preload[pipeline_compiler::transforms].empty()) break;
        const auto kind = draws_left ? pipeline_compiler::draws : pipeline_compiler::transforms;
        pipeline_compiler::job job = std::move(compiler->preload[kind].front());
        compiler->preload[kind].pop_front();
        if (!(job.program.empty() ? compiler->asked.insert(job.key).second
                                  : compiler->asked_transforms.insert(job.program).second)) {
            preload_finished(kind, false);
            continue;
        }
        ++compiler->building;
        lock.unlock();
        const VkPipeline pipeline = job.program.empty() ? build_pipeline(job.state, job.assembly, &job.key.fragment, job.blend, job.blender)
                                                        : build_program(job.program);
        lock.lock();
        if (job.program.empty()) compiler->built.emplace_back(job.key, pipeline);
        else compiler->built_transforms.emplace_back(std::move(job.program), pipeline);
        --compiler->building;
        preload_finished(kind, true);
#if !defined(__APPLE__) // (as compile_specialized)
        if (!compiler->preload_left) {
            lock.unlock();
            save_pipeline_cache();
            lock.lock();
        }
#endif
    }
}

void NVxx_renderer::compile_specialized(pipeline_compiler::kind kind) {
#if defined(__APPLE__)
    pthread_setname_np(kind == pipeline_compiler::draws ? "nvxx-pipelines" : "nvxx-transforms");
#elif !defined(_WIN32) // no pthread names on Windows
    pthread_setname_np(pthread_self(), kind == pipeline_compiler::draws ? "nvxx-pipelines" : "nvxx-transforms");
#endif
    std::unique_lock lock(compiler->lock);
    const auto ready = [this, kind] {
        return compiler->stopping || !compiler->jobs[kind].empty() ||
               (compiler->preloading && !compiler->preload[kind].empty());
    };
    for (;;) {
#if defined(__ANDROID__)
        // Android ends an app without teardown. A pipeline built during a save waits for it:
        // MoltenVK holds the cache's lock throughout.
        if (compiler->unsaved[kind] && !compiler->wake[kind].wait_for(lock, std::chrono::seconds(3), ready)) {
            compiler->unsaved[kind] = false;
            lock.unlock();
            save_pipeline_cache();
            lock.lock();
            continue;
        }
#endif
        // Pipelines the pack's file lacks are written once there has been nothing to build for two seconds:
        // a run that never reaches teardown keeps them.
        if ((!compiler->new_draws.empty() || !compiler->new_transforms.empty()) &&
            !compiler->wake[kind].wait_for(lock, std::chrono::seconds(2), ready)) {
            lock.unlock();
            save_shader_pack();
            lock.lock();
            continue;
        }
        compiler->wake[kind].wait(lock, ready);
        if (compiler->stopping) return;
        const bool preloaded = compiler->jobs[kind].empty();
        std::deque<pipeline_compiler::job> &queue = preloaded ? compiler->preload[kind] : compiler->jobs[kind];
        pipeline_compiler::job job = std::move(queue.front());
        queue.pop_front();
        if (preloaded && !(job.program.empty() ? compiler->asked.insert(job.key).second
                                               : compiler->asked_transforms.insert(job.program).second)) {
            preload_finished(kind, false);
            continue;
        }
        ++compiler->building;
        lock.unlock();
        const VkPipeline pipeline = job.program.empty() ? build_pipeline(job.state, job.assembly, &job.key.fragment, job.blend, job.blender)
                                                        : build_program(job.program);
        lock.lock();
#if defined(__ANDROID__)
        compiler->unsaved[kind] = true;
#endif
        if (job.program.empty()) compiler->built.emplace_back(job.key, pipeline);
        else compiler->built_transforms.emplace_back(std::move(job.program), pipeline);
        --compiler->building;
        if (!preloaded) continue;
        preload_finished(kind, true);
#if !defined(__APPLE__) // (MoltenVK would hold a draw's compile up meanwhile, and Metal keeps what it compiled itself)
        if (!compiler->preload_left) {
            lock.unlock();
            save_pipeline_cache();
            lock.lock();
        }
#endif
    }
}

bool NVxx_renderer::compiling() const {
    std::lock_guard guard(compiler->lock);
    return compiler->building || !compiler->jobs[pipeline_compiler::draws].empty() ||
           !compiler->jobs[pipeline_compiler::transforms].empty();
}

// The fixed function's back faces and rarer specular states, whose draws are few.
VkPipeline NVxx_renderer::general_transform() {
    if (!general_transform_shader && (general_transform_shader = load_shader(nvxx_transform_general_spv, sizeof nvxx_transform_general_spv)))
        general_transform_pipeline = build_transform(nullptr, general_transform_shader);
    return general_transform_pipeline ? general_transform_pipeline : transform_pipeline;
}

VkPipeline NVxx_renderer::build_transform(const std::vector<u32> *words, VkShaderModule module, VkPipelineCache into) {
    if (!module) return {};
    VkComputePipelineCreateInfo compute{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    compute.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    compute.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    compute.stage.module = module;
    compute.stage.pName = "main";
    compute.layout = transform_layout;
    std::vector<u32> constants;
    std::vector<VkSpecializationMapEntry> entries;
    VkSpecializationInfo specialization{};
    if (words) {
        constants = *words;
        for (u32 i = 0; i < constants.size(); ++i) entries.push_back({i, static_cast<u32>(i * sizeof(u32)), sizeof(u32)});
        specialization.mapEntryCount = static_cast<u32>(entries.size());
        specialization.pMapEntries = entries.data();
        specialization.dataSize = constants.size() * sizeof(u32);
        specialization.pData = constants.data();
        compute.stage.pSpecializationInfo = &specialization;
    }
    VkPipeline pipeline{};
    const timed_ns creating{pipeline_ns};
    pipeline_count.add(1);
    const VkPipelineCache cache = into ? into : words ? compile_caches[pipeline_compiler::transforms] : pipeline_cache;
    if (const VkResult result = vkCreateComputePipelines(ctx->device, cache, 1, &compute, nullptr, &pipeline);
        result != VK_SUCCESS) {
        compiler->failed.store(true, std::memory_order_relaxed);
        std::fprintf(stderr, "\nNVxx_renderer: transform pipeline creation failed (%d)", static_cast<i32>(result));
        return {};
    }
    return pipeline;
}

VkPipeline NVxx_renderer::build_program(const std::vector<u32> &words) {
    if (!generate_transforms) return build_transform(&words, transform_specialized_shaders[transform_slots_class(words[0])]);
    std::vector<u32> code;
    {
        // (One module at a time: the shader pack's threads make them too.)
        std::lock_guard guard(compiler->generating);
        code = transform_generator->module(words);
    }
    const VkShaderModule module = load_shader(code.data(), code.size() * sizeof(u32));
    if (!module) return {};
    const VkPipeline pipeline = build_transform(nullptr, module, compile_caches[pipeline_compiler::transforms]);
    vkDestroyShaderModule(ctx->device, module, nullptr);
    return pipeline;
}

VkPipeline NVxx_renderer::specialized_transform(const std::vector<u32> &words) {
    if (!specializing || static_cast<i64>(words[0]) > transform_words_most) return {};
    if (const auto found = specialized_transforms.find(words); found != specialized_transforms.end()) return found->second;
    std::lock_guard guard(compiler->lock);
    for (auto &[done, pipeline] : compiler->built_transforms) specialized_transforms.emplace(std::move(done), pipeline);
    compiler->built_transforms.clear();
    if (const auto found = specialized_transforms.find(words); found != specialized_transforms.end()) return found->second;
    if (compiler->asked_transforms.insert(words).second) enqueue_compile({{}, {}, {}, words});
    return {};
}

void NVxx_renderer::stop_compiler() {
    std::vector<pthread_t> helpers;
    {
        std::lock_guard guard(compiler->lock);
        compiler->stopping = true;
        helpers.swap(compiler->helpers);
    }
    for (pthread_t helper : helpers) pthread_join(helper, nullptr);
    for (auto kind : {pipeline_compiler::draws, pipeline_compiler::transforms}) {
        compiler->wake[kind].notify_all();
        if (compiler->started[kind]) pthread_join(compiler->threads[kind], nullptr);
        compiler->started[kind] = false;
        compiler->jobs[kind].clear();
        compiler->preload[kind].clear();
    }
    compiler->preloading = false;
    compiler->preload_total = 0; // (nothing of the pack is left to wait for)
    for (auto &[done, pipeline] : compiler->built) specialized.emplace(done, pipeline);
    for (auto &[done, pipeline] : compiler->built_transforms) specialized_transforms.emplace(done, pipeline);
    compiler->built.clear();
    compiler->built_transforms.clear();
    compiler->asked.clear();
    compiler->asked_transforms.clear();
    compiler->stopping = false;
    for (auto &[key, pipeline] : specialized)
        if (pipeline) vkDestroyPipeline(ctx->device, pipeline, nullptr);
    specialized.clear();
    for (auto &[key, pipeline] : specialized_transforms)
        if (pipeline) vkDestroyPipeline(ctx->device, pipeline, nullptr);
    specialized_transforms.clear();
}

VkPipeline NVxx_renderer::build_pipeline(const NVxx::graphics::render_state_t &state, topology assembly,
                                         const fragment_words *fragment, NVxx::target_blend target, bool blender, u32 extra) {
    VkPipelineShaderStageCreateInfo shaders[2]{};
    shaders[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    shaders[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    // The plane's vertex values only for the fragment variants that read them, and a triangle's other corners only for
    // the draws whose coordinates wrap around a cylinder.
    const bool wrap = (fragment ? fragment->words[41] : extra) & wrap_bit;
    shaders[0].module = wrap ? plane_depth(state) ? plane_wrap_vertex_shader : wrap_vertex_shader
                             : plane_depth(state) ? plane_vertex_shader : vertex_shader;
    shaders[0].pName = "main";
    shaders[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    shaders[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    const VkShaderModule modules[8]{fragment_shader, depth_fragment_shader, blend_fragment_shader,
                                    blend_depth_fragment_shader, {}, depth_plane_fragment_shader, {},
                                    blend_depth_plane_fragment_shader};
    const u32 variant = fragment_variant(state, target);
    shaders[1].module = modules[variant];
    // Apple's GPUs drew a pass that went over a surface again, an EQUAL depth test, through the
    // reading shader short of the depth the pass before had left with the other one, at scattered
    // pixels along its triangles' edges, though both place every vertex alike.
    const bool shader_blending = blends_in_shader(target, fragment && blender);
    const colour_write writing = writing_of(state, target, fragment && blender);
    VkShaderModule trimmed{};
    const bool uber = !fragment && !shader_blending && uber_shaders[0];
    if (uber) shaders[1].module = dual_shaders[0] && variant < 2 ? dual_shaders[variant] : uber_shaders[variant];
    if (shader_blending)
        shaders[1].module = plane_depth(state)    ? reads_depth_plane_fragment_shader
                            : writes_depth(state) ? reads_depth_fragment_shader : reads_fragment_shader;
    // A shader pack made on another device may ask for a variant this one has no shader for.
    if (!shaders[0].module || !shaders[1].module) return {};
    shaders[1].pName = "main";
    // Constant 44, SPEC_EXACT_EDGES, is the renderer's for every pipeline.
    std::array<u32, 45> constants{};
    std::array<VkSpecializationMapEntry, 45> entries{};
    VkSpecializationInfo specialization{};
    if (fragment) {
        constants[0] = fold_key_modes ? 1u : 3u;
        std::copy(fragment->words.begin(), fragment->words.end(), constants.begin() + 1);
        constants[42] &= ~wrap_bit; // the vertex stage's
        constants[44] = exact_edges;
        for (u32 i = 0; i < entries.size(); ++i) entries[i] = {i, static_cast<u32>(i * sizeof(u32)), sizeof(u32)};
        specialization.mapEntryCount = static_cast<u32>(entries.size());
        specialization.pMapEntries = entries.data();
        specialization.dataSize = sizeof constants;
        specialization.pData = constants.data();
        shaders[1].pSpecializationInfo = &specialization;
        const std::span<const u32> trimmable[8]{nvxx_trimmed_plain_spv, nvxx_trimmed_depth_spv, nvxx_trimmed_blend_spv,
                                                nvxx_trimmed_blend_depth_spv, {}, nvxx_trimmed_depth_plane_spv, {},
                                                nvxx_trimmed_blend_depth_plane_spv};
        if (trim_draws && !shader_blending && !trimmable[variant].empty())
            if (const std::vector<u32> code = spirv_trim(trimmable[variant], constants); !code.empty())
                if ((trimmed = load_shader(code.data(), code.size() * sizeof(u32)))) {
                    shaders[1].module = trimmed;
                    shaders[1].pSpecializationInfo = nullptr;
                }
    } else if (const u32 features = uber ? 0 : (state.blend_equation & signed_equation ? signed_bit : 0) | (extra & ~wrap_bit) |
                                               (state.color_space_convert ? color_space_bit : 0)) {
        // A pipeline for any draw stands in for a draw's own until that is built.
        constants[0] = features;
        constants[1] = exact_edges;
        entries[0] = {42, 0, sizeof(u32)};
        entries[1] = {44, sizeof(u32), sizeof(u32)};
        specialization.mapEntryCount = 2;
        specialization.pMapEntries = entries.data();
        specialization.dataSize = 2 * sizeof(u32);
        specialization.pData = constants.data();
        shaders[1].pSpecializationInfo = &specialization;
    } else if (exact_edges) {
        constants[0] = 1u;
        entries[0] = {44, 0, sizeof(u32)};
        specialization.mapEntryCount = 1;
        specialization.pMapEntries = entries.data();
        specialization.dataSize = sizeof(u32);
        specialization.pData = constants.data();
        shaders[1].pSpecializationInfo = &specialization;
    }
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = assembly == topology::points ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST
                : assembly == topology::lines          ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    // A line: filled, never culled, and without the polygon offset's slope, which the rasteriser
    // gives polygons only.
    const bool line_quads = assembly == topology::line_quads;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = line_quads ? VK_POLYGON_MODE_FILL
                                    : polygon_mode(state.cull_enable && state.cull_face == 0x0404
                                                       ? state.back_polygon_mode : state.front_polygon_mode);
    raster.lineWidth = 1.f;
    raster.depthBiasEnable = offset_enabled(state) && !writes_depth(state) && !line_quads;
    raster.depthClampEnable = state.depth_clamp && ctx->depth_clamp;
    raster.frontFace = state.front_face == 0x0901
        ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    if (!state.cull_enable || line_quads) raster.cullMode = VK_CULL_MODE_NONE;
    else if (state.cull_face == 0x0404) raster.cullMode = VK_CULL_MODE_FRONT_BIT;
    else if (state.cull_face == 0x0405) raster.cullMode = VK_CULL_MODE_BACK_BIT;
    else if (state.cull_face == 0x0408) raster.cullMode = VK_CULL_MODE_FRONT_AND_BACK;
    else raster.cullMode = VK_CULL_MODE_NONE;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depth.depthTestEnable = state.depth_test_enable;
    depth.depthWriteEnable = state.depth_mask;
    depth.depthCompareOp = compare_op(state.depth_func);
    depth.stencilTestEnable = state.stencil_test_enable;
    VkStencilOpState stencil{};
    stencil.failOp = stencil_op(state.stencil_op_fail);
    stencil.passOp = stencil_op(state.stencil_op_zpass);
    stencil.depthFailOp = stencil_op(state.stencil_op_zfail);
    stencil.compareOp = compare_op(state.stencil_func);
    stencil.compareMask = state.stencil_read_mask;
    stencil.writeMask = state.stencil_write_enable ? state.stencil_write_mask : 0;
    stencil.reference = state.stencil_ref;
    depth.front = depth.back = stencil;
    VkPipelineColorBlendAttachmentState attachment = blend_attachment(state, target);
    if (shader_blending) {
        attachment.blendEnable = VK_FALSE;
        attachment.colorWriteMask = writing == colour_write::none ? 0 : VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                                                        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    }
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1; blend.pAttachments = &attachment;
    std::vector<VkDynamicState> dynamics{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                                         VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                                         VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
                                         VK_DYNAMIC_STATE_STENCIL_REFERENCE};
    if (ctx->dynamic_raster) {
        for (VkDynamicState state_kind : {VK_DYNAMIC_STATE_CULL_MODE_EXT, VK_DYNAMIC_STATE_FRONT_FACE_EXT,
                                          VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE_EXT,
                                          VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE_EXT,
                                          VK_DYNAMIC_STATE_STENCIL_OP_EXT, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE_EXT})
            dynamics.push_back(state_kind);
        if (ctx->dynamic_polygon) dynamics.push_back(VK_DYNAMIC_STATE_POLYGON_MODE_EXT);
        if (ctx->dynamic_polygon && ctx->depth_clamp) dynamics.push_back(VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT);
        if (ctx->dynamic_blend)
            for (VkDynamicState state_kind : {VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT,
                                              VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT,
                                              VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT})
                dynamics.push_back(state_kind);
    }
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = static_cast<u32>(dynamics.size()); dynamic.pDynamicStates = dynamics.data();
    const VkFormat color_format = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rendering.viewMask = stereo ? 3u : 0u;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachmentFormats = &color_format;
    rendering.depthAttachmentFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
    rendering.stencilAttachmentFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
    // The shader's input attachment 0 is the colour attachment, so the device reads the pixel the
    // fragment draws rather than the image: Metal's framebuffer fetch.
    const u32 colour_input = 0;
    VkRenderingInputAttachmentIndexInfoKHR inputs{VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO_KHR};
    inputs.colorAttachmentCount = 1;
    inputs.pColorAttachmentInputIndices = &colour_input;
    if (shader_blending) rendering.pNext = &inputs;
    VkGraphicsPipelineCreateInfo create{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    create.pNext = &rendering;
    create.stageCount = 2; create.pStages = shaders;
    create.pVertexInputState = &vi; create.pInputAssemblyState = &ia;
    create.pViewportState = &viewport; create.pRasterizationState = &raster;
    create.pMultisampleState = &multisample; create.pDepthStencilState = &depth;
    create.pColorBlendState = &blend; create.pDynamicState = &dynamic;
    create.layout = pipeline_layout;
    VkPipeline pipeline{};
    const timed_ns creating{pipeline_ns};
    pipeline_count.add(1);
    const VkPipelineCache cache = fragment ? compile_caches[pipeline_compiler::draws] : pipeline_cache;
    const VkResult result = vkCreateGraphicsPipelines(ctx->device, cache, 1, &create, nullptr, &pipeline);
    if (trimmed) vkDestroyShaderModule(ctx->device, trimmed, nullptr);
    if (result != VK_SUCCESS) {
        compiler->failed.store(true, std::memory_order_relaxed);
        std::fprintf(stderr, "\nNVxx_renderer: pipeline creation failed (%d)", static_cast<i32>(result));
        return {};
    }
    return pipeline;
}

void NVxx_renderer::set_raster_state(VkCommandBuffer command, const NVxx::graphics::render_state_t &state,
                                     topology assembly, NVxx::target_blend blend) {
    raster_values v{};
    v.compare_mask = state.stencil_read_mask;
    v.write_mask = state.stencil_write_enable ? state.stencil_write_mask : 0;
    v.reference = state.stencil_ref;
    const bool line_quads = assembly == topology::line_quads;
    if (ctx->dynamic_raster) {
        if (ctx->dynamic_blend) {
            const VkPipelineColorBlendAttachmentState attachment = blend_attachment(state, blend);
            v.blend_enable = attachment.blendEnable;
            v.channels = attachment.colorWriteMask;
            v.equation = {static_cast<u32>(attachment.srcColorBlendFactor), static_cast<u32>(attachment.dstColorBlendFactor),
                          static_cast<u32>(attachment.colorBlendOp), static_cast<u32>(attachment.srcAlphaBlendFactor),
                          static_cast<u32>(attachment.dstAlphaBlendFactor), static_cast<u32>(attachment.alphaBlendOp)};
        }
        VkCullModeFlags cull = VK_CULL_MODE_NONE;
        if (state.cull_enable && !line_quads) {
            if (state.cull_face == 0x0404) cull = VK_CULL_MODE_FRONT_BIT;
            else if (state.cull_face == 0x0405) cull = VK_CULL_MODE_BACK_BIT;
            else if (state.cull_face == 0x0408) cull = VK_CULL_MODE_FRONT_AND_BACK;
        }
        v.cull = cull;
        v.front = state.front_face == 0x0901 ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
        v.polygon = line_quads ? VK_POLYGON_MODE_FILL
                               : polygon_mode(state.cull_enable && state.cull_face == 0x0404 ? state.back_polygon_mode
                                                                                              : state.front_polygon_mode);
        v.bias_enable = offset_enabled(state) && !writes_depth(state) && !line_quads;
        v.clamp = state.depth_clamp != 0;
        v.depth_test = state.depth_test_enable != 0;
        v.depth_write = state.depth_mask != 0;
        v.depth_op = compare_op(state.depth_func);
        v.stencil_test = state.stencil_test_enable != 0;
        v.stencil_ops = {static_cast<u32>(stencil_op(state.stencil_op_fail)), static_cast<u32>(stencil_op(state.stencil_op_zpass)),
                         static_cast<u32>(stencil_op(state.stencil_op_zfail)), static_cast<u32>(compare_op(state.stencil_func))};
    }
    const raster_values *was = in_pass.known ? &in_pass.raster : nullptr;
    const auto changed = [&](auto raster_values::*field) { return !was || !(was->*field == v.*field); };
    if (changed(&raster_values::compare_mask))
        vkCmdSetStencilCompareMask(command, VK_STENCIL_FACE_FRONT_AND_BACK, v.compare_mask);
    if (changed(&raster_values::write_mask)) vkCmdSetStencilWriteMask(command, VK_STENCIL_FACE_FRONT_AND_BACK, v.write_mask);
    if (changed(&raster_values::reference)) vkCmdSetStencilReference(command, VK_STENCIL_FACE_FRONT_AND_BACK, v.reference);
    if (!ctx->dynamic_raster) {
        in_pass.raster = v;
        return;
    }
    if (ctx->dynamic_blend) {
        if (changed(&raster_values::blend_enable)) {
            const VkBool32 enable = v.blend_enable;
            ctx->CmdSetColorBlendEnable(command, 0, 1, &enable);
        }
        if (changed(&raster_values::equation)) {
            const auto &e = v.equation;
            const VkColorBlendEquationEXT equation{static_cast<VkBlendFactor>(e[0]), static_cast<VkBlendFactor>(e[1]), static_cast<VkBlendOp>(e[2]),
                                                   static_cast<VkBlendFactor>(e[3]), static_cast<VkBlendFactor>(e[4]), static_cast<VkBlendOp>(e[5])};
            ctx->CmdSetColorBlendEquation(command, 0, 1, &equation);
        }
        if (changed(&raster_values::channels)) {
            const VkColorComponentFlags channels = v.channels;
            ctx->CmdSetColorWriteMask(command, 0, 1, &channels);
        }
    }
    if (changed(&raster_values::cull)) ctx->CmdSetCullMode(command, v.cull);
    if (changed(&raster_values::front)) ctx->CmdSetFrontFace(command, static_cast<VkFrontFace>(v.front));
    if (ctx->dynamic_polygon && changed(&raster_values::polygon)) ctx->CmdSetPolygonMode(command, static_cast<VkPolygonMode>(v.polygon));
    if (changed(&raster_values::bias_enable)) ctx->CmdSetDepthBiasEnable(command, v.bias_enable);
    if (ctx->dynamic_polygon && ctx->depth_clamp && changed(&raster_values::clamp)) ctx->CmdSetDepthClampEnable(command, v.clamp);
    if (changed(&raster_values::depth_test)) ctx->CmdSetDepthTestEnable(command, v.depth_test);
    if (changed(&raster_values::depth_write)) ctx->CmdSetDepthWriteEnable(command, v.depth_write);
    if (changed(&raster_values::depth_op)) ctx->CmdSetDepthCompareOp(command, static_cast<VkCompareOp>(v.depth_op));
    if (changed(&raster_values::stencil_test)) ctx->CmdSetStencilTestEnable(command, v.stencil_test);
    if (changed(&raster_values::stencil_ops)) {
        const auto &o = v.stencil_ops;
        ctx->CmdSetStencilOp(command, VK_STENCIL_FACE_FRONT_AND_BACK, static_cast<VkStencilOp>(o[0]), static_cast<VkStencilOp>(o[1]),
                             static_cast<VkStencilOp>(o[2]), static_cast<VkCompareOp>(o[3]));
    }
    in_pass.raster = v;
}

// CLEAR_SURFACE's colour bits (R 4, G 5, B 6, A 7).
VkPipeline NVxx_renderer::get_clear_pipeline(u32 channels) {
    channels &= 0xf;
    if (clear_pipelines[channels]) return clear_pipelines[channels];
    if (!clear_vertex || !clear_fragment) return {};
    if (!clear_layout) {
        const VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4 * sizeof(f32)};
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.pushConstantRangeCount = 1;
        pli.pPushConstantRanges = &range;
        if (vkCreatePipelineLayout(ctx->device, &pli, nullptr, &clear_layout) != VK_SUCCESS) return {};
    }
    VkPipelineShaderStageCreateInfo shaders[2]{};
    shaders[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    shaders[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    shaders[0].module = clear_vertex;
    shaders[0].pName = "main";
    shaders[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    shaders[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    shaders[1].module = clear_fragment;
    shaders[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1.f;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState attachment{};
    if (channels & 1) attachment.colorWriteMask |= VK_COLOR_COMPONENT_R_BIT;
    if (channels & 2) attachment.colorWriteMask |= VK_COLOR_COMPONENT_G_BIT;
    if (channels & 4) attachment.colorWriteMask |= VK_COLOR_COMPONENT_B_BIT;
    if (channels & 8) attachment.colorWriteMask |= VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1;
    blend.pAttachments = &attachment;
    const VkDynamicState dynamics[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 2;
    dynamic.pDynamicStates = dynamics;
    const VkFormat color_format = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rendering.viewMask = stereo ? 3u : 0u;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachmentFormats = &color_format;
    rendering.depthAttachmentFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
    rendering.stencilAttachmentFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
    VkGraphicsPipelineCreateInfo create{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    create.pNext = &rendering;
    create.stageCount = 2;
    create.pStages = shaders;
    create.pVertexInputState = &vi;
    create.pInputAssemblyState = &ia;
    create.pViewportState = &viewport;
    create.pRasterizationState = &raster;
    create.pMultisampleState = &multisample;
    create.pDepthStencilState = &depth;
    create.pColorBlendState = &blend;
    create.pDynamicState = &dynamic;
    create.layout = clear_layout;
    if (vkCreateGraphicsPipelines(ctx->device, pipeline_cache, 1, &create, nullptr, &clear_pipelines[channels]) !=
        VK_SUCCESS) {
        std::fprintf(stderr, "\nNVxx_renderer: clear pipeline creation failed");
        clear_pipelines[channels] = VK_NULL_HANDLE;
    }
    return clear_pipelines[channels];
}

// No stencil can be written from a shader here.
bool NVxx_renderer::make_zeta_pipelines(bool floating, bool forms, bool z16) {
    const u32 form = (floating ? 1u : 0u) | (z16 ? 2u : 0u);
    if (forms ? zeta_form_pipeline[form] != VK_NULL_HANDLE : blit_pipeline && zeta_colour_pipeline[floating] && colour_zeta_depth_pipeline[floating] && colour_zeta_stencil_pipeline)
        return true;
    if (!clear_vertex || !blit_fragment || !zeta_colour_fragment || !colour_zeta_fragment) return false;
    if (!zeta_set_layout) {
        std::array<VkDescriptorSetLayoutBinding, 2> bindings{};
        for (u32 i = 0; i < 2; ++i)
            bindings[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo create{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        create.bindingCount = static_cast<u32>(bindings.size());
        create.pBindings = bindings.data();
        if (vkCreateDescriptorSetLayout(ctx->device, &create, nullptr, &zeta_set_layout) != VK_SUCCESS) return false;
    }
    if (!zeta_layout) {
        // As the draws' layout below this set, so that a blit or a conversion among them leaves their sets bound.
        const VkPushConstantRange range{zeta_stages, 0, sizeof(draw_push)};
        std::array<VkDescriptorSetLayout, zeta_set + 1> sets{descriptor_layout, vertex_layout, pixel_layout, zeta_set_layout};
        VkDescriptorSetLayout empty{};
        if (!pixel_layout) {
            const VkDescriptorSetLayoutCreateInfo create{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            if (vkCreateDescriptorSetLayout(ctx->device, &create, nullptr, &empty) != VK_SUCCESS) return false;
            sets[2] = empty;
        }
        VkPipelineLayoutCreateInfo create{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        create.setLayoutCount = static_cast<u32>(sets.size());
        create.pSetLayouts = sets.data();
        create.pushConstantRangeCount = 1;
        create.pPushConstantRanges = &range;
        const VkResult made = vkCreatePipelineLayout(ctx->device, &create, nullptr, &zeta_layout);
        if (empty) vkDestroyDescriptorSetLayout(ctx->device, empty, nullptr);
        if (made != VK_SUCCESS) return false;
    }
    if (!zeta_sampler) {
        VkSamplerCreateInfo create{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        create.magFilter = create.minFilter = VK_FILTER_NEAREST;
        create.addressModeU = create.addressModeV = create.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (vkCreateSampler(ctx->device, &create, nullptr, &zeta_sampler) != VK_SUCCESS) return false;
    }
    const std::array<VkBool32, 2> constants{floating, z16};
    const std::array<VkSpecializationMapEntry, 2> entries{{{0, 0, sizeof(VkBool32)}, {1, sizeof(VkBool32), sizeof(VkBool32)}}};
    const VkSpecializationInfo specialization{forms ? 2u : 1u, entries.data(), sizeof constants, constants.data()};
    const auto make = [&](VkShaderModule fragment, bool colour, bool depth, bool stencil, VkPipeline &out,
                          VkFormat color_format = VK_FORMAT_R8G8B8A8_UNORM) {
        const bool blends = fragment == blit_fragment;
        if (out) return true;
        VkPipelineShaderStageCreateInfo shaders[2]{};
        shaders[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        shaders[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        shaders[0].module = clear_vertex;
        shaders[0].pName = "main";
        shaders[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        shaders[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        shaders[1].module = fragment;
        shaders[1].pName = "main";
        shaders[1].pSpecializationInfo = blends ? nullptr : &specialization;
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        viewport.viewportCount = viewport.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        raster.polygonMode = VK_POLYGON_MODE_FILL;
        raster.cullMode = VK_CULL_MODE_NONE;
        raster.lineWidth = 1.f;
        VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineDepthStencilStateCreateInfo depth_state{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        depth_state.depthTestEnable = depth_state.depthWriteEnable = depth;
        depth_state.depthCompareOp = VK_COMPARE_OP_ALWAYS;
        depth_state.stencilTestEnable = stencil;
        depth_state.front = {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS, 0xff,
                             0, 0xff};
        depth_state.back = depth_state.front;
        VkPipelineColorBlendAttachmentState attachment{};
        attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                                    VK_COLOR_COMPONENT_A_BIT;
        VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        if (blends) {
            attachment.blendEnable = true;
            attachment.srcColorBlendFactor = attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_CONSTANT_COLOR;
            attachment.dstColorBlendFactor = attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        }
        blend.attachmentCount = colour ? 1 : 0;
        blend.pAttachments = &attachment;
        const VkDynamicState stencil_dynamics[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                                                   VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
        const VkDynamicState blend_dynamics[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS};
        VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dynamic.dynamicStateCount = stencil ? 4 : blends ? 3 : 2;
        dynamic.pDynamicStates = blends ? blend_dynamics : stencil_dynamics;
        VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        rendering.viewMask = stereo ? 3u : 0u;
        rendering.colorAttachmentCount = colour ? 1 : 0;
        rendering.pColorAttachmentFormats = &color_format;
        rendering.depthAttachmentFormat = colour ? VK_FORMAT_UNDEFINED : VK_FORMAT_D32_SFLOAT_S8_UINT;
        rendering.stencilAttachmentFormat = rendering.depthAttachmentFormat;
        VkGraphicsPipelineCreateInfo create{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        create.pNext = &rendering;
        create.stageCount = 2;
        create.pStages = shaders;
        create.pVertexInputState = &vi;
        create.pInputAssemblyState = &ia;
        create.pViewportState = &viewport;
        create.pRasterizationState = &raster;
        create.pMultisampleState = &multisample;
        create.pDepthStencilState = &depth_state;
        create.pColorBlendState = &blend;
        create.pDynamicState = &dynamic;
        create.layout = zeta_layout;
        if (vkCreateGraphicsPipelines(ctx->device, pipeline_cache, 1, &create, nullptr, &out) == VK_SUCCESS) return true;
        std::fprintf(stderr, "\nNVxx_renderer: blit or zeta conversion pipeline creation failed");
        out = VK_NULL_HANDLE;
        return false;
    };
    if (forms) return zeta_form_fragment && make(zeta_form_fragment, false, true, false, zeta_form_pipeline[form]);
    // An R16_UNORM color attachment is not required of every device: without it a Y16 read of a zeta buffer goes on
    // reading memory, and the blits and the other conversions are not held back.
    if (zeta_y16_fragment && !zeta_y16_tried[floating]) {
        zeta_y16_tried[floating] = true;
        make(zeta_y16_fragment, true, false, false, zeta_y16_pipeline[floating], VK_FORMAT_R16_UNORM);
    }
    return make(blit_fragment, true, false, false, blit_pipeline) &&
           make(zeta_colour_fragment, true, false, false, zeta_colour_pipeline[floating]) &&
           make(colour_zeta_fragment, false, true, false, colour_zeta_depth_pipeline[floating]) &&
           make(colour_zeta_fragment, false, false, true, colour_zeta_stencil_pipeline);
}

VkDescriptorSet NVxx_renderer::make_zeta_descriptor(VkImageView first, VkImageView second) {
    VkDescriptorSetAllocateInfo allocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocation.descriptorSetCount = 1;
    allocation.pSetLayouts = &zeta_set_layout;
    VkDescriptorSet set{};
    for (;;) {
        if (descriptor_pool_in_use == descriptor_pools.size() && !add_descriptor_pool()) return {};
        allocation.descriptorPool = descriptor_pools[descriptor_pool_in_use];
        const VkResult result = vkAllocateDescriptorSets(ctx->device, &allocation, &set);
        if (result == VK_SUCCESS) break;
        if (result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL) return {};
        ++descriptor_pool_in_use;
    }
    const std::array<VkDescriptorImageInfo, 2> images{{{zeta_sampler, first, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                                       {zeta_sampler, second, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}}};
    std::array<VkWriteDescriptorSet, 2> writes{};
    for (u32 i = 0; i < 2; ++i) {
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[i].pImageInfo = &images[i];
    }
    vkUpdateDescriptorSets(ctx->device, second ? 2 : 1, writes.data(), 0, nullptr);
    return set;
}

bool NVxx_renderer::add_descriptor_pool() {
    const std::array<VkDescriptorPoolSize, 3> sizes{{
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 24576},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2048},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2048},
    }};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = 2048;
    dpi.poolSizeCount = static_cast<u32>(sizes.size());
    dpi.pPoolSizes = sizes.data();
    VkDescriptorPool pool{};
    if (vkCreateDescriptorPool(ctx->device, &dpi, nullptr, &pool) != VK_SUCCESS) return false;
    descriptor_pools.push_back(pool);
    return true;
}

VkDescriptorSet NVxx_renderer::make_descriptor(
    const std::array<VkImageView, 4> &views, const std::array<VkImageView, 4> &volumes,
    const std::array<VkImageView, 4> &signed_views, const std::array<VkSampler, 4> &samplers) {
    const texture_binding binding{views, volumes, signed_views, samplers};
    if (last_binding_set && binding == last_binding) return last_binding_set;
    if (const auto found = descriptor_sets.find(binding); found != descriptor_sets.end()) {
        last_binding = binding;
        return last_binding_set = found->second;
    }
    VkDescriptorSetAllocateInfo allocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocation.descriptorSetCount = 1;
    allocation.pSetLayouts = &descriptor_layout;
    VkDescriptorSet set{};
    for (;;) {
        if (descriptor_pool_in_use == descriptor_pools.size() && !add_descriptor_pool()) return {};
        allocation.descriptorPool = descriptor_pools[descriptor_pool_in_use];
        const VkResult result = vkAllocateDescriptorSets(ctx->device, &allocation, &set);
        if (result == VK_SUCCESS) break;
        if (result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL) return {};
        ++descriptor_pool_in_use;
    }
    std::array<VkDescriptorImageInfo, 12> images{};
    std::array<VkWriteDescriptorSet, 14> writes{};
    for (u32 i = 0; i < 12; ++i) {
        const u32 binding_index = i < 4 ? i : i + 1;
        const VkImageView view = i < 4 ? views[i] : i < 8 ? volumes[i - 4] : signed_views[i - 8];
        images[i] = {samplers[i % 4], view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[i].dstSet = set; writes[i].dstBinding = binding_index;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[i].pImageInfo = &images[i];
    }
    VkDescriptorBufferInfo state{state_buffer, 0, sizeof(draw_state_gpu)};
    writes[12] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    writes[12].dstSet = set; writes[12].dstBinding = 4;
    writes[12].descriptorCount = 1;
    writes[12].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    writes[12].pBufferInfo = &state;
    VkDescriptorBufferInfo far{far_reads.buffer, 0, VK_WHOLE_SIZE};
    writes[13] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    writes[13].dstSet = set; writes[13].dstBinding = 13;
    writes[13].descriptorCount = 1;
    writes[13].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[13].pBufferInfo = &far;
    vkUpdateDescriptorSets(ctx->device, static_cast<u32>(writes.size()) - (far_reads.buffer ? 0 : 1), writes.data(), 0, nullptr);
    descriptor_sets.emplace(binding, set);
    last_binding = binding;
    return last_binding_set = set;
}

void NVxx_renderer::submit_transfer(VkCommandBuffer command, VkBuffer staging, void *allocation) {
    vkEndCommandBuffer(command);
    submission made{};
    made.number = ++submitted_count;
    if (!spare_fences.empty()) {
        made.fence = spare_fences.back();
        spare_fences.pop_back();
    } else {
        VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        vkCreateFence(ctx->device, &fence, nullptr, &made.fence);
    }
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &command;
    check(vkQueueSubmit(ctx->queue, 1, &submit, made.fence), "vkQueueSubmit");
    made.commands = command;
    if (staging) made.staging.emplace_back(staging, allocation);
    submissions.push_back(std::move(made));
}

void NVxx_renderer::submit(VkCommandBuffer commands, VkCommandBuffer uploads, std::function<void()> ready,
                           VkCommandBuffer before) {
    const bool timed = busy_slot != ~0u && commands == busy_command;
    if (uploads) {
        if (timed && busy_uploads)
            vkCmdWriteTimestamp(uploads, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, busy_pool, busy_slot * 4 + 1);
        vkEndCommandBuffer(uploads);
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &uploads;
        check(vkQueueSubmit(ctx->queue, 1, &submit, VK_NULL_HANDLE), "vkQueueSubmit");
    }
    if (before) vkEndCommandBuffer(before);
    vkEndCommandBuffer(commands);
    submission made{};
    made.number = ++submitted_count;
    if (!spare_fences.empty()) {
        made.fence = spare_fences.back();
        spare_fences.pop_back();
    } else {
        VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        vkCreateFence(ctx->device, &fence, nullptr, &made.fence);
    }
    const std::array<VkCommandBuffer, 2> both{before, commands};
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = before ? 2 : 1;
    submit.pCommandBuffers = before ? both.data() : &commands;
    check(vkQueueSubmit(ctx->queue, 1, &submit, made.fence), "vkQueueSubmit");
    made.commands = commands;
    made.uploads = uploads;
    made.before = before;
    made.staging = std::move(upload_staging);
    upload_staging.clear();
    for (i32 which = 0; which < 2; ++which) {
        upload_ring &ring = ring_of(which);
        made.ring_end[which] = ring.head;
        made.ring_bytes[which] = ring.pending;
        ring.pending = 0;
    }
    made.timed = timing_pending;
    timing_pending = false;
    made.reports = std::move(report_steps);
    report_steps.clear();
    made.ready = std::move(ready);
    made.occlusion = occlusion_pool;
    if (timed) {
        made.busy_slot = busy_slot;
        made.busy_uploads = busy_uploads && uploads;
        busy_slot = ~0u;
        busy_command = VK_NULL_HANDLE;
    }
    submissions.push_back(std::move(made));
    for (auto &destroy : recorded_destroys) deferred_destroys.emplace_back(submitted_count, std::move(destroy));
    recorded_destroys.clear();
}

bool NVxx_renderer::arm_busy_timing() {
    if (busy_pool) return true;
    if (busy_unavailable) return false;
    busy_unavailable = true;
    if (!(ctx->props.limits.timestampPeriod > 0)) return false;
    u32 families = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(ctx->phys, &families, nullptr);
    std::vector<VkQueueFamilyProperties> family(families);
    vkGetPhysicalDeviceQueueFamilyProperties(ctx->phys, &families, family.data());
    const u32 bits = ctx->queue_family < families ? family[ctx->queue_family].timestampValidBits : 0;
    if (!bits) return false;
    VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    info.queryType = VK_QUERY_TYPE_TIMESTAMP;
    info.queryCount = busy_slots * 4;
    if (vkCreateQueryPool(ctx->device, &info, nullptr, &busy_pool) != VK_SUCCESS) {
        busy_pool = VK_NULL_HANDLE;
        return false;
    }
    busy_valid = bits >= 64 ? ~0ull : (1ull << bits) - 1;
    busy_unavailable = false;
    return true;
}

void NVxx_renderer::stamp_uploads(VkCommandBuffer uploads) {
    if (busy_slot == ~0u) return;
    vkCmdResetQueryPool(uploads, busy_pool, busy_slot * 4, 2);
    vkCmdWriteTimestamp(uploads, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, busy_pool, busy_slot * 4);
    busy_uploads = true;
}

void NVxx_renderer::count_busy(u64 start, u64 end) {
    start &= busy_valid;
    end &= busy_valid;
    if (end <= start) return;
    if (busy_end > end + static_cast<u64>(1e9 / ctx->props.limits.timestampPeriod)) busy_end = 0;
    const u64 from = std::max(start, busy_end);
    if (end > from) gpu_busy_ns.add(static_cast<u64>(static_cast<f64>(end - from) * ctx->props.limits.timestampPeriod));
    busy_end = std::max(busy_end, end);
}

void NVxx_renderer::settle_reports(const std::vector<report_step> &steps, const u64 *samples) {
    for (const report_step &step : steps) switch (step.what) {
        case report_step::kind::samples:
            if (samples) {
                // A stereo pass's views count in queries of their own, or all in the first.
                u64 counted = 0;
                for (u32 view = 0; view < step.views; ++view) counted += samples[step.value + view];
                const u64 per = static_cast<u64>(step.sixths_squared) * step.views;
                zpass_count += (counted * scale_one * scale_one + per / 2) / per;
            }
            break;
        case report_step::kind::clear: zpass_count = 0; break;
        case report_step::kind::publish:
            if (reports) reports->publish(step.value, static_cast<u32>(std::min<u64>(zpass_count, 0xffffffffu)));
            break;
    }
}

NVxx::target_blend NVxx_renderer::target_blend_for(const NVxx::graphics::draw_capture_t &draw, u32 stage,
                                                   const fragment_words &fragment, u32 &kind) {
    // A multisampled target's samples are pixels of their own.
    if (NVxx::samples_across(draw.surface_state.format) != 1 || NVxx::samples_down(draw.surface_state.format) != 1)
        return NVxx::target_blend::none;
    NVxx::target_blend blend = NVxx::target_blend::none;
    if (shader_blends()) {
        if (NVxx::reads_target_pixel(draw, stage)) blend = NVxx::target_blend::pixel;
    } else if (blend_fragment_shader && blend_depth_fragment_shader &&
               // Line smoothing scales alpha after the combiners.
               !draw.raster.line_smooth) {
        using capture = NVxx::graphics::draw_capture_t;
        static_assert(std::tuple_size_v<decltype(blend_inputs::words)> ==
                          5 + 3 * std::extent_v<decltype(capture::stages)> +
                          std::tuple_size_v<decltype(capture::color_icw)> + std::tuple_size_v<decltype(capture::color_ocw)> +
                          std::tuple_size_v<decltype(capture::alpha_icw)> + std::tuple_size_v<decltype(capture::alpha_ocw)> +
                          std::tuple_size_v<decltype(capture::factor0)> + std::tuple_size_v<decltype(capture::factor1)> + 5,
                      "blend_inputs::words holds exactly the words written below");
        blend_inputs inputs;
        auto *w = inputs.words.data();
        *w++ = stage;
        *w++ = draw.rs.blend_enable;
        *w++ = draw.rs.alpha_test_enable;
        *w++ = draw.surface_state.format;
        *w++ = draw.stage_program;
        for (const auto &read : draw.stages) {
            *w++ = read.format;
            *w++ = read.filter;
            *w++ = read.control0;
        }
        for (const auto *words : {&draw.color_icw, &draw.color_ocw, &draw.alpha_icw, &draw.alpha_ocw, &draw.factor0, &draw.factor1})
            w = std::copy(words->begin(), words->end(), w);
        for (const u32 word : {draw.combiner_control, draw.final0, draw.final1, draw.final_factor0, draw.final_factor1}) *w++ = word;
        if (const auto found = target_blends.find(inputs); found != target_blends.end()) {
            blend = found->second;
        } else {
            blend = NVxx::target_blend_of(draw, stage);
            if (target_blends.size() >= 4096) target_blends.clear();
            target_blends.emplace(inputs, blend);
        }
    }
    if (blend == NVxx::target_blend::none) return blend;
    u64 hash = (static_cast<u64>(draw.prog_start) << 8 | static_cast<u64>(draw.execution_mode) << 4 | stage) * 0x9e3779b97f4a7c15ull;
    for (u32 word : fragment.words) hash = (hash ^ word) * 0x100000001b3ull;
    const auto [at, added] = target_kinds.try_emplace(hash, static_cast<u32>(target_kinds.size()));
    if (at->second >= target_kind_limit) return NVxx::target_blend::none;
    if (far_kinds.size() < target_kind_limit) far_kinds.resize(target_kind_limit);
    if (far_kinds[at->second]) return NVxx::target_blend::none;
    kind = at->second;
    return blend;
}

void NVxx_renderer::note_far_reads() {
    vmaInvalidateAllocation(allocator, static_cast<VmaAllocation>(far_reads.allocation), 0, VK_WHOLE_SIZE);
    const volatile u32 *bits = static_cast<const volatile u32 *>(far_reads.map);
    const size_t used = std::min<size_t>((target_kinds.size() + 31) / 32, far_kinds.size() / 32);
    for (u32 word = 0; word < used; ++word)
        for (u32 set = bits[word]; set; set &= set - 1) {
            const u32 kind = word * 32 + static_cast<u32>(std::countr_zero(set));
            if (far_kinds[kind]) continue;
            far_kinds[kind] = true;
            report_unmodelled("NVxx renderer", "a draw reading the target it draws into away from the pixel it draws "
                                               "(blended as reading that pixel until seen, a copy after)");
        }
}

void NVxx_renderer::retire(submission &done) {
    for (i32 which = 0; which < 2; ++which)
        if (done.ring_bytes[which]) {
            upload_ring &ring = ring_of(which);
            ring.tail = done.ring_end[which];
            ring.used -= std::min(ring.used, done.ring_bytes[which]);
        }
    if (far_reads.map) note_far_reads();
    if (done.timed) {
        u64 stamps[3]{};
        if (vkGetQueryPoolResults(ctx->device, timing_pool, 0, 3, sizeof stamps, stamps, sizeof stamps[0],
                                  VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && stamps[1] >= stamps[0]) {
            const f64 ms = static_cast<f64>(stamps[1] - stamps[0]) * ctx->props.limits.timestampPeriod / 1e6;
            timing_ms += ms;
            timed_ms_total += ms;
            ++timed_renders_total;
            if (stamps[2] >= stamps[0]) tmp_transform_ms += static_cast<f64>(stamps[2] - stamps[0]) * ctx->props.limits.timestampPeriod / 1e6;
        }
        if (++timing_renders % 64 == 0) {
            std::fprintf(stderr, "\nnvxx gpu timing: %llu renders, %.3f ms each on average, transform %.3f, passes %.1f, draws %.1f, vertices %.0f",
                         static_cast<unsigned long long>(timing_renders), timing_ms / 64, tmp_transform_ms / 64, tmp_passes / 64.0,
                         tmp_draws / 64.0, tmp_vertices / 64.0);
            timing_ms = 0;
            tmp_transform_ms = 0; tmp_passes = tmp_draws = tmp_vertices = 0;
        }
    }
    if (done.busy_slot != ~0u) {
        // Its fence has signalled: the stamps are there; one never written, NOT_READY.
        u64 stamps[4]{};
        const u32 first = done.busy_uploads ? 0 : 2;
        if (vkGetQueryPoolResults(ctx->device, busy_pool, done.busy_slot * 4 + first, 4 - first,
                                  sizeof(u64) * (4 - first), stamps + first, sizeof(u64),
                                  VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            if (done.busy_uploads) count_busy(stamps[0], stamps[1]);
            count_busy(stamps[2], stamps[3]);
            gpu_timed_renders.add(1);
        }
    }
    if (!done.reports.empty()) {
        u32 queries = 0;
        for (const report_step &step : done.reports)
            if (step.what == report_step::kind::samples) queries = std::max(queries, step.value + step.views);
        std::vector<u64> samples(queries);
        if (queries && vkGetQueryPoolResults(ctx->device, done.occlusion, 0, queries, queries * sizeof(u64),
                                             samples.data(), sizeof(u64),
                                             VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS)
            std::fill(samples.begin(), samples.end(), 0);
        settle_reports(done.reports, samples.data());
    }
    vkFreeCommandBuffers(ctx->device, command_pool, 1, &done.commands);
    if (done.uploads) vkFreeCommandBuffers(ctx->device, command_pool, 1, &done.uploads);
    if (done.before) vkFreeCommandBuffers(ctx->device, command_pool, 1, &done.before);
    for (auto &[buffer, allocation] : done.staging)
        vmaDestroyBuffer(allocator, buffer, static_cast<VmaAllocation>(allocation));
    for (const compose_buffer &made : done.composed) keep_compose_buffer(made);
    if (!done.overlay_sets.empty())
        vkFreeDescriptorSets(ctx->device, overlay_pool, static_cast<u32>(done.overlay_sets.size()), done.overlay_sets.data());
    fences->let_go(done.fence);
    vkResetFences(ctx->device, 1, &done.fence);
    spare_fences.push_back(done.fence);
    retired_through = std::max(retired_through, done.number);
    if (!done.ready && ready_work.empty()) completed_count = done.number;
    else ready_work.emplace_back(done.number, std::move(done.ready));
}

void NVxx_renderer::check(VkResult result, const char *what) {
    if (result >= VK_SUCCESS || failed) return;
    failed = true;
    std::fprintf(stderr, "[nvxx] %s failed (VkResult %d%s): the renderer draws nothing from here on\n", what, static_cast<i32>(result),
                 result == VK_ERROR_DEVICE_LOST ? ", the GPU device was lost" : "");
}

void NVxx_renderer::finish_render() {
    wait_through(~static_cast<u64>(0));
}

void NVxx_renderer::wait_through(u64 through) {
    while (!submissions.empty() && submissions.front().number <= through) {
        submission &oldest = submissions.front();
        {
            const timed_ns waiting{gpu_wait_ns};
            check(vkWaitForFences(ctx->device, 1, &oldest.fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
        }
        retire(oldest);
        submissions.pop_front();
    }
    collect_retired();
}

void NVxx_renderer::defer_destroy(std::function<void()> destroy) {
    if (recording_render) recorded_destroys.push_back(std::move(destroy));
    else if (submissions.empty()) destroy();
    else deferred_destroys.emplace_back(submitted_count, std::move(destroy));
}

void NVxx_renderer::collect_retired() {
    while (!deferred_destroys.empty() &&
           (submissions.empty() || deferred_destroys.front().first <= retired_through)) {
        deferred_destroys.front().second();
        deferred_destroys.pop_front();
    }
}

void NVxx_renderer::exchange_frame(frame_set &saved) {
    for (auto [mine, theirs] : std::initializer_list<std::pair<host_buffer *, host_buffer *>>{
             {&vertex_inputs, &saved.vertex_inputs}, {&vertex_states, &saved.vertex_states},
             {&vertex_programs, &saved.vertex_programs}, {&vertex_constants, &saved.vertex_constants},
             {&fixed_states, &saved.fixed_states}, {&vertex_chunks, &saved.vertex_chunks},
             {&transformed, &saved.transformed}, {&index_buffer, &saved.index_buffer},
             {&segment_buffer, &saved.segment_buffer},
             {&vertex_raw, &saved.vertex_raw}, {&vertex_of, &saved.vertex_of},
             {&index_record_buffer, &saved.index_record_buffer}, {&index_element_buffer, &saved.index_element_buffer},
             {&decode_chunk_buffer, &saved.decode_chunk_buffer}})
        std::swap(*mine, *theirs);
    std::swap(vertex_pool, saved.vertex_pool);
    std::swap(descriptor_pools, saved.descriptor_pools);
    std::swap(descriptor_pool_in_use, saved.descriptor_pool_in_use);
    std::swap(descriptor_sets, saved.descriptor_sets);
    std::swap(state_buffer, saved.state_buffer);
    std::swap(state_allocation, saved.state_allocation);
    std::swap(state_map, saved.state_map);
    std::swap(state_capacity, saved.state_capacity);
    std::swap(occlusion_pool, saved.occlusion_pool);
    std::swap(occlusion_capacity, saved.occlusion_capacity);
}

void NVxx_renderer::preallocate_frame() {
    if (vertex_inputs.buffer) return;
    constexpr VkBufferUsageFlags storage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    const struct { host_buffer *buffer; size_t bytes; VkBufferUsageFlags usage; } sized[] = {
        {&vertex_inputs, static_cast<size_t>(16) << 20, storage}, {&vertex_states, static_cast<size_t>(2) << 20, storage},
        {&vertex_programs, static_cast<size_t>(1) << 20, storage}, {&vertex_constants, static_cast<size_t>(8) << 20, storage},
        {&fixed_states, static_cast<size_t>(2) << 20, storage}, {&vertex_chunks, static_cast<size_t>(2) << 20, storage},
        {&segment_buffer, static_cast<size_t>(1) << 20, storage},
        {&index_buffer, static_cast<size_t>(8) << 20, VK_BUFFER_USAGE_INDEX_BUFFER_BIT | storage}, {&vertex_raw, static_cast<size_t>(8) << 20, raw_usage},
        {&vertex_of, static_cast<size_t>(1) << 20, storage}, {&index_record_buffer, static_cast<size_t>(1) << 20, storage},
        {&index_element_buffer, static_cast<size_t>(4) << 20, storage}, {&decode_chunk_buffer, static_cast<size_t>(1) << 20, storage}};
    for (const auto &each : sized)
        if (ensure_buffer(*each.buffer, each.bytes, each.usage) && each.buffer->map) {
            std::memset(each.buffer->map, 0, each.buffer->capacity);
            vmaFlushAllocation(allocator, static_cast<VmaAllocation>(each.buffer->allocation), 0, VK_WHOLE_SIZE);
        }
    ensure_buffer(transformed, static_cast<size_t>(32) << 20, storage, vertex_check, !vertex_check);
}

void NVxx_renderer::begin_frame() {
    if (renders_in_flight <= 1 || timing_pool || vertex_check || index_check) {
        finish_render();
        preallocate_frame();
        return;
    }
    if (frame_sets.size() != renders_in_flight) {
        frame_sets.resize(renders_in_flight);
        frame_last.assign(renders_in_flight, 0);
    }
    exchange_frame(frame_sets[frame_index]);
    frame_last[frame_index] = submitted_count;
    frame_index = (frame_index + 1) % renders_in_flight;
    exchange_frame(frame_sets[frame_index]);
    wait_through(frame_last[frame_index]);
    preallocate_frame();
    if (!vertex_pool) {
        const VkDescriptorPoolSize sizes{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, vertex_binding_count};
        VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpi.maxSets = 1;
        dpi.poolSizeCount = 1;
        dpi.pPoolSizes = &sizes;
        if (vkCreateDescriptorPool(ctx->device, &dpi, nullptr, &vertex_pool) != VK_SUCCESS) vertex_pool = VK_NULL_HANDLE;
    }
}

void NVxx_renderer::destroy_frame_resources() {
    for (host_buffer *buffer : {&vertex_inputs, &vertex_states, &vertex_programs, &vertex_constants, &fixed_states,
                                &vertex_chunks, &transformed, &index_buffer, &segment_buffer,
                                &vertex_raw, &vertex_of, &index_record_buffer, &index_element_buffer,
                                &decode_chunk_buffer})
        destroy_buffer(*buffer);
    if (vertex_pool) vkDestroyDescriptorPool(ctx->device, vertex_pool, nullptr);
    vertex_pool = VK_NULL_HANDLE;
    if (state_buffer)
        vmaDestroyBuffer(allocator, state_buffer,
                         static_cast<VmaAllocation>(state_allocation));
    state_buffer = VK_NULL_HANDLE;
    state_allocation = state_map = nullptr;
    state_capacity = 0;
    for (VkDescriptorPool pool : descriptor_pools) vkDestroyDescriptorPool(ctx->device, pool, nullptr);
    descriptor_pools.clear();
    descriptor_pool_in_use = 0;
    descriptor_sets.clear();
    last_binding_set = VK_NULL_HANDLE;
    if (occlusion_pool) vkDestroyQueryPool(ctx->device, occlusion_pool, nullptr);
    occlusion_pool = VK_NULL_HANDLE;
    occlusion_capacity = 0;
}

void NVxx_renderer::complete(bool wait) {
    if (wait) finish_render();
    while (!submissions.empty()) {
        const VkResult status = vkGetFenceStatus(ctx->device, submissions.front().fence);
        check(status, "vkGetFenceStatus");
        if (status != VK_SUCCESS) break;
        retire(submissions.front());
        submissions.pop_front();
    }
    while (!ready_work.empty()) {
        auto [number, work] = std::move(ready_work.front());
        ready_work.pop_front();
        if (work) work();
        completed_count = number;
    }
}

bool NVxx_renderer::watch_oldest() {
    if (submissions.empty()) return false;
    fences->watch(ctx->device, submissions.front().fence);
    return true;
}

void NVxx_renderer::complete_within(u64 timeout_ns) {
    if (!submissions.empty()) {
        const timed_ns waiting{gpu_wait_ns};
        const VkResult status = vkWaitForFences(ctx->device, 1, &submissions.front().fence, VK_TRUE, timeout_ns);
        if (status != VK_TIMEOUT) check(status, "vkWaitForFences");
    }
    complete(false);
}

void NVxx_renderer::render(NVxx::render_batch &batch) {
    fit_commands(batch.commands);
    render_scale_now();
    if (!batch.commands.empty()) {
        draw(batch, &NVxx_renderer::select_display);
        return;
    }
    if (!initialized) return;
    finish_render();
    apply_textures(batch);
    VkCommandBuffer command_buffer = begin_command();
    select_display(batch, command_buffer);
    submit_and_wait(command_buffer);
}

namespace {
bool renders_alike(const NVxx::graphics::draw_capture_t &a, const NVxx::graphics::draw_capture_t &b) {
    const auto same = [&](const auto &first, const auto &last) {
        const u8 *from = reinterpret_cast<const u8 *>(&first), *to = reinterpret_cast<const u8 *>(&last + 1);
        return std::memcmp(from, reinterpret_cast<const u8 *>(&b) + (from - reinterpret_cast<const u8 *>(&a)),
                           static_cast<size_t>(to - from)) == 0;
    };
    return a.prim == b.prim && a.count_zpass == b.count_zpass && same(a.stages, a.eye_vector) &&
           same(a.blend_color, a.raster) &&
           (a.fixed_function == b.fixed_function || pixel_fog_of(a.fixed_function.get()) == pixel_fog_of(b.fixed_function.get()));
}

bool culls_one_face(const NVxx::graphics::draw_capture_t &draw) {
    for (const auto &part : draw.parts)
        if (part.cull_face != draw.rs.cull_face) return false;
    return true;
}

bool reads_depth_texture(const NVxx::graphics::draw_capture_t &draw) {
    for (const auto &stage : draw.stages)
        if (NVxx::depth_texture_bits((stage.format >> 8) & 0xff)) return true;
    return false;
}
}

void NVxx_renderer::draw(NVxx::render_batch &work, finish_step finish) {
    if (!initialized) return;
    std::optional<own_time_ns> timed;
    if (cpu_timing) timed.emplace(draw_cpu_ns, gpu_wait_ns);
    const auto &commands = work.commands;
    if (commands.empty()) return;
#if defined(NVXX_KEPT_VERTICES)
    raw_table = &work.raw_table;
#endif
    batch.clear();
    for (const auto &command : commands)
        if (const auto *draw_command = std::get_if<NVxx::graphics::draw_capture_t>(&command))
            draw_command->input_record = draw_command->elements_at = ~0u;
    debug_batch = work.debug;
    raw_batch = !debug_batch && (raw_fetch == 2 || (raw_fetch == 1 && queued_behind > 0));
    if (debug_batch) {
        work.fog_carry = carried_fog();
        work.decode_draws();
    }
    else work.decode_draws(vertex_check ? nullptr : &batch.inputs, raw_batch ? &batch.raw : nullptr, vertex_check);
    begin_frame();
#if defined(NVXX_KEPT_VERTICES)
    ++raw_serial;
#endif
    for (size_t pool = 0; pool <= descriptor_pool_in_use && pool < descriptor_pools.size(); ++pool)
        vkResetDescriptorPool(ctx->device, descriptor_pools[pool], 0);
    descriptor_pool_in_use = 0;
    descriptor_sets.clear();
    last_binding_set = VK_NULL_HANDLE;
    ++render_generation;
    apply_textures(work);
    stage_textures(work);

    report_steps.clear();
    u32 counted = 0;
    for (const auto &command : commands)
        if (const auto *draw_command = std::get_if<NVxx::graphics::draw_capture_t>(&command);
            draw_command && draw_command->count_zpass)
            counted += std::max(1u, static_cast<u32>(draw_command->parts.size())) * eye_layers();
    if (counted > occlusion_capacity) {
        if (occlusion_pool) vkDestroyQueryPool(ctx->device, occlusion_pool, nullptr);
        occlusion_pool = VK_NULL_HANDLE;
        VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        info.queryType = VK_QUERY_TYPE_OCCLUSION;
        info.queryCount = std::max({counted, occlusion_capacity * 2, 64u});
        occlusion_capacity = vkCreateQueryPool(ctx->device, &info, nullptr, &occlusion_pool) == VK_SUCCESS
            ? info.queryCount : 0;
    }

    measure_surfaces(commands);
    for (const auto &command : commands)
        if (!std::holds_alternative<NVxx::graphics::report_capture_t>(command))
            get_surface(NVxx::command_surface(command));

    std::vector<draw_state_gpu> states;
    std::vector<prepared_draw> &draws = prepared_draws;
    draws.clear();
    screen_shapes.clear();
    states.reserve(commands.size()); draws.reserve(commands.size());
    const auto prepare_all = [&]<bool debug, bool check, bool lod_bias>() {
        for (const auto &command : commands) {
            const auto *draw_command = std::get_if<NVxx::graphics::draw_capture_t>(&command);
            if (!draw_command) continue;
            prepared_draw prepared{draw_command};
            if (!prepare_vertices<debug, check>(*draw_command, prepared)) continue;
            prepared.state_index = static_cast<u32>(states.size());
            states.push_back(make_state(*draw_command, prepared));
            if constexpr (lod_bias) add_lod_biases(states.back(), *draw_command);
            draws.push_back(prepared);
        }
    };
    const auto prepare = [&]<bool debug, bool check>() {
        if (ctx->sampler_lod_bias) prepare_all.template operator()<debug, check, false>();
        else prepare_all.template operator()<debug, check, true>();
    };
    if (debug_batch) {
        if (index_check) prepare.template operator()<true, true>();
        else prepare.template operator()<true, false>();
    } else {
        if (index_check) prepare.template operator()<false, true>();
        else prepare.template operator()<false, false>();
    }
    // Above 1x, a level of detail as the console's for memory textures drawn into swizzled targets, in 1/256.
    const i32 scale_bias = render_sixths > 6 && std::any_of(work.targets.begin(), work.targets.end(), [](const auto &t) {
        return t.state.type == 2;
    }) ? static_cast<i32>(std::lround(256.0 * std::log2(render_sixths / 6.0))) : 0;
    if (scale_bias) add_scale_lod_biases(work, states, draws, scale_bias);
    find_fog_writer();
    // Draw both: each draw's state again for its mirror pass into a console-size copy, at twin_state_base on.
    const bool mirror_on = mirroring(), shrink_on = shrinking();
    const size_t twin_state_base = states.size();
    if (mirror_on) [[unlikely]] {
        states.reserve(twin_state_base * 2);
        for (size_t i = 0; i < twin_state_base; ++i) states.push_back(states[i]);
    }
    ensure_state_buffer(std::max<size_t>(states.size(), 1) * state_stride);
    const VkDescriptorSet vertex_set = upload_vertices();
    batch_vertex_set = vertex_set;
    if (raw_batch) work.give_back_raw();
    if (!state_map || !vertex_set) {
        for (const auto &command : commands)
            if (const auto *report = std::get_if<NVxx::graphics::report_capture_t>(&command))
                report_steps.push_back({report->serial ? report_step::kind::publish : report_step::kind::clear,
                                        report->serial});
        settle_reports(report_steps, nullptr);
        report_steps.clear();
        return;
    }
    for (size_t i = 0; i < states.size(); ++i)
        std::memcpy(static_cast<u8 *>(state_map) + i * state_stride, &states[i], sizeof(draw_state_gpu));

    VkCommandBuffer before = begin_command();
    VkCommandBuffer command_buffer = begin_command();
    recording_render = true;
    busy_slot = ~0u;
    busy_uploads = false;
    if (busy_timing && submissions.size() < busy_slots && arm_busy_timing()) {
        busy_slot = busy_next++ % busy_slots;
        busy_command = command_buffer;
        vkCmdResetQueryPool(before, busy_pool, busy_slot * 4 + 2, 2);
    }
    if (renders_in_flight > 1) {
        VkMemoryBarrier all{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        all.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        all.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(before, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0, 1, &all, 0, nullptr, 0, nullptr);
    }
    if (busy_slot != ~0u) vkCmdWriteTimestamp(before, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, busy_pool, busy_slot * 4 + 2);
    if (timing_pool) {
        vkCmdResetQueryPool(before, timing_pool, 0, 3);
        vkCmdWriteTimestamp(before, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, timing_pool, 0);
    }
    if (counted && occlusion_pool)
        vkCmdResetQueryPool(before, occlusion_pool, 0, std::min(counted, occlusion_capacity));
    u32 next_query = 0;
#if defined(NVXX_KEPT_VERTICES)
    gather_kept_raw(before, vertex_set);
#endif
    if (batch.decode_count) decode_raw(before, vertex_set);
    if (!batch.chunks.empty()) transform_vertices(before, vertex_set);
    if (!batch.index_records.empty()) assemble_indices(before, vertex_set);
    if (timing_pool) vkCmdWriteTimestamp(before, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, timing_pool, 2);
    bounds_command = before;
    bounds_recorded = false;
    tmp_draws += draws.size(); tmp_vertices += batch.vertices;
    vkCmdBindDescriptorSets(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 1, 1, &vertex_set,
                            0, nullptr);
    vkCmdBindIndexBuffer(command_buffer, index_buffer.buffer, 0, VK_INDEX_TYPE_UINT32);
    size_t next_draw = 0;
    recording = {&draws, &states, &next_draw};
    const struct recording_over {
        NVxx_renderer &self;
        ~recording_over() { self.recording = {}; }
    } recording_ends{*this};
    display_candidate = nullptr;
    // On the Metal path every pass loads and stores its whole attachments. A barrier, a texture read
    // from a surface drawn to earlier, cannot sit inside a pass.
    gpu_surface *open_target = nullptr;
    bool mirror_pass = false; // Draw both: this command again, into its target's console-size copy
    const VkImageLayout drawn_layout = shader_blends() ? VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR
                                                       : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    bool written_since_read = false;
    const auto before_pixel_read = [&] {
        if (!written_since_read) return;
        VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
        vkCmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_DEPENDENCY_BY_REGION_BIT, 1, &barrier, 0, nullptr,
                             0, nullptr);
        written_since_read = false;
    };
    VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    u32 pass_channels = 0;
    const auto end_pass = [&] {
        if (!open_target) return;
        open_target->channels |= pass_channels;
        pass_channels = 0;
        ctx->CmdEndRendering(command_buffer);
        if (open_target->smaller_alias) [[unlikely]] give_larger_aliases(command_buffer, *open_target);
        if (open_target->row_inner) [[unlikely]] give_row_holder(command_buffer, *open_target);
        open_target = nullptr;
    };
    const auto begin_pass = [&](gpu_surface *target) {
        if (open_target == target) return;
        end_pass();
        take_alias_colour(command_buffer, target);
        if (target->row_inner) [[unlikely]] take_row_holder(command_buffer, *target);
        if (target->depth->two_forms) [[unlikely]] take_other_form(command_buffer, *target->depth);
        if (target->depth->under_colour)
            if (gpu_surface *over = colour_over_zeta(*target->depth); over && over != target)
                colour_as_zeta(command_buffer, *target->depth, *over);
        if (target->over_zeta) take_zeta_colour(command_buffer, *target);
        ++tmp_passes;
        image_barrier(command_buffer, target->color, VK_IMAGE_ASPECT_COLOR_BIT, target->color_layout, drawn_layout);
        image_barrier(command_buffer, target->depth->image,
                      VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                      target->depth->layout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        color = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        color.imageView = stereo ? target->color_eyes_view : target->color_view;
        color.imageLayout = drawn_layout;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        depth = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        depth.imageView = stereo ? target->depth->eyes_view : target->depth->view;
        depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        rendering = {VK_STRUCTURE_TYPE_RENDERING_INFO};
        rendering.renderArea.extent = {scaled(target->width, target->sixths), scaled(target->height, target->sixths)};
        rendering.layerCount = 1;
        rendering.viewMask = stereo ? 3u : 0u;
        rendering.colorAttachmentCount = 1; rendering.pColorAttachments = &color;
        rendering.pDepthAttachment = &depth; rendering.pStencilAttachment = &depth;
        ctx->CmdBeginRendering(command_buffer, &rendering);
        open_target = target;
        written_since_read = false;
        in_pass.known = false;
    };
    const auto drew = [&](const NVxx::graphics::draw_capture_t &command, gpu_surface *target, colour_write writing) {
        if (command.rs.color_mask) target->drawn = ++draw_serial;
        pass_channels |= command.rs.color_mask;
        written_since_read |= writing != colour_write::none;
        // A stencil test whose operations all keep the value writes nothing (a count drawn into the zeta buffer's
        // memory as color, tested in the same pass, is still the newer).
        const auto changes = [](u32 op) { return stencil_op(op) != VK_STENCIL_OP_KEEP; };
        if ((command.rs.depth_test_enable && command.rs.depth_mask) ||
            (command.rs.stencil_test_enable && command.rs.stencil_write_mask &&
             (changes(command.rs.stencil_op_fail) || changes(command.rs.stencil_op_zfail) ||
              changes(command.rs.stencil_op_zpass))))
            target->depth->written = ++draw_serial;
        if (!target->is_twin && composes_display(*target)) display_candidate = target;
    };
    struct {
        const NVxx::graphics::draw_capture_t *command{};
        gpu_surface *target{};
        colour_write writing{};
        u32 first_index{}, index_count{};
        bool four_by_four{};
        u32 vertex_base{};
    } run;
    // A draw whose records are the corners of quads, in order, four by four.
    const auto four_by_four = [](const NVxx::graphics::draw_capture_t &command, const prepared_draw &draw) {
        return draw.assembly == topology::triangles && command.elements.empty() && command.parts.empty() &&
               draw.vertex_base < 1u << 24 &&
               (command.prim == 8 ? command.records % 4 == 0 : command.prim > 5 && command.records == 4);
    };
    const auto end_run = [&] {
        if (!run.command) return;
        vkCmdDrawIndexed(command_buffer, run.index_count, 1, run.first_index, 0, 0);
        run.command = nullptr;
    };
    struct draw_pass {
        NVxx::graphics::render_state_t rs;
        u32 flags{};
        u32 vertex_base{}; // past the draw's, for the back faces'
        i32 first_vertex{};
    };
    std::array<draw_pass, 4> passes;
    if (shader_blends())
        for (size_t index = 0; index < commands.size(); ++index) {
            const auto *command = std::get_if<NVxx::graphics::draw_capture_t>(&commands[index]);
            const u8 sampled = work.sampled_targets.empty() ? 0xff : work.sampled_targets[index];
            if (!command || !(sampled & 0xf)) continue;
            for (u32 stage = 0; stage < 4; ++stage)
                if (((sampled >> stage) & 1) && (command->stages[stage].control0 & (1u << 30)) &&
                    command->stages[stage].offset == command->surface_state.color_offset &&
                    NVxx::reads_target_pixel(*command, stage))
                    if (gpu_surface *source = sampled_surface(command->stages[stage])) source->pixel_read = true;
        }
    const prepared_draw *scratch_draw = nullptr; // the last draw plan_scratch took, and the stage that reads the target
    u32 scratch_stage = 0;
    size_t next_switch = 0;
    const NVxx::graphics::render_command *switch_at =
        work.texture_switches.empty() ? nullptr : commands.data() + work.texture_switches.front().command;
    // Draw both: a run of clears and draws into one small target is recorded twice, the second time (mirror_pass) into its
    // console-size copy, which reads the copies of the small targets it samples (twin_reads): one pass for each, not
    // one for each draw (a frame of Fable took 4.7 ms of GPU time so, 3.9 now, 3.2 without the copies).
    gpu_surface *mirror_of = nullptr;
    size_t mirror_begin = 0, mirror_end = 0, mirror_draw = 0; // the run's commands and its first prepared draw
    const auto in_mirror_run = [&](const NVxx::graphics::render_command &next) {
        return &next != switch_at && !std::holds_alternative<NVxx::graphics::report_capture_t>(next) &&
               !std::holds_alternative<NVxx::graphics::blit_capture_t>(next) &&
               get_surface(NVxx::command_surface(next)) == mirror_of;
    };
    for (size_t at = 0;; ++at) {
        if (mirror_on) [[unlikely]] {
            if (mirror_pass && at == mirror_end) {
                end_run();
                mirror_pass = false;
                mirror_of = nullptr;
            } else if (!mirror_pass && mirror_of && (at == commands.size() || !in_mirror_run(commands[at]))) {
                end_run(); // the full-scale draw, held for a like one after it, goes into its own pass
                mirror_end = at;
                at = mirror_begin;
                next_draw = mirror_draw;
                mirror_pass = true;
            }
        }
        if (at == commands.size()) break;
        const auto &recorded = commands[at];
        if (&recorded == switch_at && !mirror_pass) [[unlikely]] {
            end_run();
            switch_at = switch_textures(work, next_switch);
        }
        if (run.command) {
            const auto *next = std::get_if<NVxx::graphics::draw_capture_t>(&recorded);
            const size_t index = static_cast<size_t>(&recorded - commands.data());
            if (next && next_draw < draws.size() && draws[next_draw].command == next &&
                draws[next_draw].first_index == run.first_index + run.index_count &&
                !draws[next_draw].alone && !work.sampled_targets.empty() &&
                !(work.sampled_targets[index] & 0xf) && renders_alike(*run.command, *next) && culls_one_face(*next) &&
                !(mirror_on && (run.target->is_twin || run.target->twin)) &&
                (run.target->sixths == scale_one ||
                 (four_by_four(*next, draws[next_draw]) == run.four_by_four &&
                  (!run.four_by_four || (draws[next_draw].vertex_base - run.vertex_base) % 4 == 0))) &&
                (next->raster.shade_mode != 0x1d00 ||
                 (flat_quads_of(*next) == flat_quads_of(*run.command) && (draws[next_draw].vertex_base - run.vertex_base) % 2 == 0))) {
                run.index_count += draws[next_draw++].index_count;
                drew(*next, run.target, run.writing);
                continue;
            }
            end_run();
        }
        if (const auto *report = std::get_if<NVxx::graphics::report_capture_t>(&recorded)) {
            report_steps.push_back({report->serial ? report_step::kind::publish : report_step::kind::clear,
                                    report->serial});
            continue;
        }
        twin_reads = twin_read::none;
        const auto &surface = NVxx::command_surface(recorded);
        gpu_surface *target = mirror_pass ? mirror_of->twin : get_surface(surface);
        if (!target) continue;
        if (!mirror_pass && mirror_on) [[unlikely]] {
            const bool blit = std::holds_alternative<NVxx::graphics::blit_capture_t>(recorded);
            if (!blit && twin_candidate(*target)) {
                if (gpu_surface *twin = ensure_twin(*target)) {
                    twin->depth = target->depth;
                    twin->pixel_read = target->pixel_read;
                    if (!target->twin_valid) {
                        end_pass();
                        resync_twin(command_buffer, *target);
                        mirror_of = nullptr; // the copy holds what the run has drawn so far
                    }
                    if (!mirror_of) {
                        mirror_of = target;
                        mirror_begin = at;
                        mirror_draw = next_draw;
                    }
                }
            } else {
                if (target->twin) target->twin_valid = false; // written once only: a blit, or no longer such a target
                mirror_of = nullptr;
            }
        }
        // Another target ends the open pass (begin_pass); ending it before this command's textures are chosen hands
        // a smaller target's pixels to the larger ones at its address first, which the textures may read (X-Men:
        // The Official Game composites its 256x256 shadow mask right after blurring into its first 128x128 pixels).
        if (open_target && open_target != target && (open_target->smaller_alias || open_target->row_inner)) [[unlikely]]
            end_pass();
        const size_t index = static_cast<size_t>(&recorded - commands.data());
        const u8 sampled = work.sampled_targets.empty() ? 0xff : work.sampled_targets[index];
        const u32 sixths = target->sixths;
        const u32 image_w = scaled(target->width, sixths), image_h = scaled(target->height, sixths);
        // The viewport covers whole pixels: AMD's Windows driver draws nothing in the partly covered last column
        // or row of a fractional one. The draws' surface size maps positions to the same place.
        VkViewport viewport{0, 0, static_cast<f32>(image_w), static_cast<f32>(image_h), 0, 1};
        // A multisampled target holds each pixel's samples as its own pixels; the clip, the clear
        // rectangle and the positions draws produce are in pixels.
        const u32 across = NVxx::samples_across(surface.format) * sixths;
        const u32 down = NVxx::samples_down(surface.format) * sixths;
        // SURFACE_CLIP bounds every draw and clear on the surface.
        const auto &clip = surface;
        VkRect2D scissor{{0, 0}, {image_w, image_h}};
        if (clip.clip_w && clip.clip_h) {
            const u32 x0 = std::min(scaled(clip.clip_x, across), image_w), y0 = std::min(scaled(clip.clip_y, down), image_h);
            scissor.offset = {static_cast<i32>(x0), static_cast<i32>(y0)};
            scissor.extent = {std::min(scaled(clip.clip_x + clip.clip_w, across), image_w) - x0,
                              std::min(scaled(clip.clip_y + clip.clip_h, down), image_h) - y0};
        }
        if (const auto *blit = std::get_if<NVxx::graphics::blit_capture_t>(&recorded)) {
            end_pass();
            copy_blit(command_buffer, *target, *blit);
            if (composes_display(*target)) display_candidate = target;
            continue;
        }
        if (std::holds_alternative<NVxx::graphics::clear_capture_t>(recorded)) {
            std::array<VkClearAttachment, 3> clear{};
            u32 count = 0;
            const u32 flags = surface.clear_flags, channels = (flags >> 4) & 0xf;
            // COLOR_CLEAR_VALUE is a pixel in the surface's own colour format.
            f32 colour[4]{};
            if (channels) NVxx::clear_color_rgba(surface.format, surface.clear_color, colour);
            if (channels == 0xf) {
                clear[count].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                std::memcpy(clear[count].clearValue.color.float32, colour, sizeof colour);
                clear[count].colorAttachment = 0;
                ++count;
            }
            if (flags & 1) {
                clear[count].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
                clear[count].clearValue.depthStencil.depth = NVxx::clear_depth(surface.format, surface.clear_zstencil);
                ++count;
            }
            if (flags & 2) {
                clear[count].aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
                clear[count].clearValue.depthStencil.stencil = surface.clear_zstencil & 0xff;
                ++count;
            }
            // The clear rectangle, the whole surface when unset, within the clip.
            const i64 x0 = std::max<i64>(scaled(surface.clear_rect_x, across), scissor.offset.x);
            const i64 y0 = std::max<i64>(scaled(surface.clear_rect_y, down), scissor.offset.y);
            const i64 x1 = std::min<i64>(surface.clear_rect_w
                ? scaled(surface.clear_rect_x + surface.clear_rect_w, across) : image_w,
                static_cast<i64>(scissor.offset.x) + scissor.extent.width);
            const i64 y1 = std::min<i64>(surface.clear_rect_h
                ? scaled(surface.clear_rect_y + surface.clear_rect_h, down) : image_h,
                static_cast<i64>(scissor.offset.y) + scissor.extent.height);
            VkClearRect rect{};
            rect.rect.offset = {static_cast<i32>(x0), static_cast<i32>(y0)};
            rect.rect.extent = {static_cast<u32>(std::max<i64>(0, x1 - x0)), static_cast<u32>(std::max<i64>(0, y1 - y0))};
            rect.layerCount = 1;
            if (rect.rect.extent.width && rect.rect.extent.height) {
                // A linear target of another format at the same offset and pitch holds the same bytes, so a clear
                // whose pixel is one byte repeated clears its share of them too: Group S Challenge clears its B8
                // shadow mask's memory as R5G6B5 at half the width.
                if (channels == 0xf && target->format_alias && NVxx::samples_across(surface.format) == 1 &&
                    NVxx::samples_down(surface.format) == 1) [[unlikely]] {
                    const u32 bytes = surface_pixel_bytes(surface.format);
                    const u32 value = surface.clear_color & (bytes == 4 ? ~0u : (1u << bytes * 8) - 1);
                    const u32 byte = value & 0xff;
                    if (value != byte * (0x01010101u >> (32 - bytes * 8)))
                        report_unmodelled("NVxx renderer", "a clear another format reads, its pixel not one byte repeated");
                    else
                        for (auto &[key, other] : surfaces) {
                            if (&other == target || !other.color || other.color_offset != target->color_offset ||
                                other.pitch != target->pitch || other.type != 1 || other.sixths != sixths ||
                                NVxx::target_format(other.format) == NVxx::target_format(target->format) ||
                                NVxx::samples_across(other.format) != 1 || NVxx::samples_down(other.format) != 1)
                                continue;
                            const u32 other_bytes = surface_pixel_bytes(other.format);
                            const i64 left = (x0 * bytes + other_bytes - 1) / other_bytes;
                            const i64 right = std::min<i64>(x1 * bytes / other_bytes, scaled(other.width, sixths));
                            const i64 bottom = std::min<i64>(y1, scaled(other.height, sixths));
                            if (right <= left || bottom <= y0) continue;
                            VkClearAttachment wipe{VK_IMAGE_ASPECT_COLOR_BIT, 0, {}};
                            NVxx::clear_color_rgba(other.format, byte * (0x01010101u >> (32 - other_bytes * 8)),
                                                   wipe.clearValue.color.float32);
                            VkClearRect area{};
                            area.rect.offset = {static_cast<i32>(left), static_cast<i32>(y0)};
                            area.rect.extent = {static_cast<u32>(right - left), static_cast<u32>(bottom - y0)};
                            area.layerCount = 1;
                            begin_pass(&other);
                            vkCmdClearAttachments(command_buffer, 1, &wipe, 1, &area);
                            other.drawn = ++draw_serial;
                            ++other.other_writes;
                            other.channels |= gpu_surface::every_channel;
                            in_pass.known = false;
                        }
                }
                if (count) {
                    begin_pass(target);
                    vkCmdClearAttachments(command_buffer, count, clear.data(), 1, &rect);
                    written_since_read |= channels == 0xf;
                    if (channels == 0xf && !rect.rect.offset.x && !rect.rect.offset.y &&
                        rect.rect.extent.width >= scaled(target->width, target->sixths) &&
                        rect.rect.extent.height >= scaled(target->height, target->sixths))
                        target->console_made = false, target->console_pure = true;
                    in_pass.known = false;
                }
                if (channels && channels != 0xf)
                    if (VkPipeline pipeline = get_clear_pipeline(channels)) {
                        begin_pass(target);
                        vkCmdSetViewport(command_buffer, 0, 1, &viewport);
                        vkCmdSetScissor(command_buffer, 0, 1, &rect.rect);
                        vkCmdBindPipeline(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
                        vkCmdPushConstants(command_buffer, clear_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof colour,
                                           colour);
                        vkCmdDraw(command_buffer, 3, 1, 0, 0);
                        written_since_read = true;
                        in_pass.known = false;
                    }
                if (channels) {
                    target->drawn = ++draw_serial;
                    ++target->other_writes;
                    target->channels |= (channels & 1) << 16 | (channels & 2) << 7 | (channels & 4) >> 2 | (channels & 8) << 21;
                }
                if (flags & 3) target->depth->written = ++draw_serial;
            }
            continue;
        }
        const auto &command = std::get<NVxx::graphics::draw_capture_t>(recorded);
        if (next_draw >= draws.size() || draws[next_draw].command != &command) continue;
        prepared_draw &draw = draws[next_draw++];
        if (target->type != surface.type) [[unlikely]] lay_out(*target, surface.type);
        struct state_swap {
            prepared_draw &draw;
            const decltype(prepared_draw::state_index) own;
            ~state_swap() { draw.state_index = own; }
        } state_swap_guard{draw, draw.state_index};
        if (mirror_pass) [[unlikely]] {
            draw.state_index = static_cast<decltype(prepared_draw::state_index)>(twin_state_base + state_swap_guard.own);
            states[draw.state_index] = states[state_swap_guard.own];
            // The copy is drawn at the console's size: its textures take the game's own LOD bias, not the render
            // scale's (add_scale_lod_biases).
            if (draw.scaled_stages && !ctx->sampler_lod_bias)
                for (u32 stage = 0; stage < 4; ++stage)
                    if ((draw.scaled_stages >> stage) & 1) {
                        u32 &word = states[draw.state_index].window[18 + stage / 2];
                        const u32 shift = stage % 2 * 16;
                        word = (word & ~(0xffffu << shift)) |
                               (static_cast<u32>(NVxx::lod_bias_of(command.stages[stage])) & 0xffff) << shift;
                    }
        }
        // A target of the console's size, below: its fragments pick a first level's nearest texel (snapped()).
        if (target->sixths != render_sixths) [[unlikely]]
            if (std::any_of(std::begin(command.stages), std::end(command.stages), first_level_nearest))
                states[draw.state_index].params[15] |= snap_bit;
        twin_reads = mirror_pass ? twin_read::mirror
                     : mirror_on && !mirror_of && command.records >= 3 && command.records <= 6 && command.parts.empty() &&
                               screen_shape_draw(command) // not a surface in the scene: Yager's sea is one square
                           ? twin_read::composite
                           : twin_read::none;
        twin_reader_area = static_cast<u64>(target->width) * target->height;
        // Shrinking: a pass in the screen's own pixels, or into a small target any flat shape.
        std::array<f32, 4> spans{};
        const bool small_target = shrink_on && twin_candidate(*target), flat = small_target && flat_pass(command, spans);
        const bool shrunk_pass = flat || (shrink_on && !small_target && command.records >= 3 && command.records <= 6 &&
                                          command.parts.empty() && screen_shape_draw(command));
        u32 shrunk_stages = 0; // read at the console's size (reads_shrunk)

        for (u32 stage = 0; stage < 4; ++stage) {
            if (!((sampled >> stage) & 1) || !(command.stages[stage].control0 & (1u << 30))) continue;
            u32 x = 0, y = 0;
            depth_target *zeta = zeta_read_as_colour(command.stages[stage], &x, &y);
            const bool y16 = ((command.stages[stage].format >> 8) & 0xff) == 0x35;
            if (!zeta || (y16 ? zeta->y16 && zeta->y16_written == zeta->written
                              : zeta->colour && zeta->colour_written == zeta->written && zeta->colour_x == x &&
                                    zeta->colour_y == y))
                continue;
            if (const gpu_surface *drawn = sampled_surface(command.stages[stage]); drawn && drawn->drawn > zeta->written)
                continue;
            end_pass();
            if (y16) zeta_as_y16(command_buffer, *zeta);
            else zeta_as_colour(command_buffer, *zeta, x, y);
        }
        // Mipmapped textures over render targets: their levels drawn as targets copied into one image (get_texture).
        for (u32 stage = 0; stage < 4; ++stage) {
            const auto &read = command.stages[stage];
            if (!((sampled >> stage) & 1) || !(read.control0 & (1u << 30)) || NVxx::layout_of(read).levels < 2) continue;
            const u32 color = (read.format >> 8) & 0xff;
            std::array<gpu_surface *, 13> levels{};
            if (current_mip_chain(read, color) || !chain_levels(read, color, levels)) continue;
            end_pass();
            make_mip_chain(command_buffer, read, color);
        }
        // Cube maps over render targets: their faces drawn as targets copied into one image (get_texture).
        for (u32 stage = 0; stage < 4; ++stage) {
            const auto &read = command.stages[stage];
            if (!((sampled >> stage) & 1) || !(read.control0 & (1u << 30)) || !(read.format & (1u << 2))) continue;
            const u32 color = (read.format >> 8) & 0xff;
            std::array<gpu_surface *, 6> faces{};
            if (current_cube(read, color) || !cube_faces(read, color, faces)) continue;
            end_pass();
            make_cube(command_buffer, read, color);
        }
        std::array<VkImageView, 4> views{}, volumes{}, signed_views{};
        std::array<VkSampler, 4> samplers{};
        const fragment_words fragment = fragment_words_of(states[draw.state_index]);
        NVxx::target_blend blend = NVxx::target_blend::none;
        u32 blend_stage = 0, blend_kind = 0;
        for (u32 stage = 0; stage < 4; ++stage) {
            gpu_texture *texture = get_texture(command.stages[stage], states[draw.state_index], stage,
                                               (sampled >> stage) & 1);
            if (stereo && !command.rs.depth_test_enable && shown_lately(target->color_offset))
                if (gpu_surface *source = (sampled >> stage) & 1 ? sampled_surface(command.stages[stage]) : nullptr;
                    source && source != target && texture && texture->image == source->color &&
                    2 * source->width >= target->width && 2 * source->height >= target->height)
                    note_shown(source->color_offset);
            views[stage] = texture && texture->view ? texture->view : white_texture.view;
            volumes[stage] = white_volume.view;
            signed_views[stage] = white_texture.view;
            if (texture && texture->volume && texture->view) {
                volumes[stage] = texture->view;
                views[stage] = white_texture.view;
            }
            // Channels the stage's filter reads as signed (FILTER bits 28-31: A, R, G, B).
            if (const u32 signed_bits = command.stages[stage].filter >> 28;
                signed_bits && (command.stages[stage].control0 & (1u << 30))) {
                if (texture && texture->own_image && !texture->volume && texture->view) {
                    if (!texture->signed_view) texture->signed_view = texture_view(*texture, true);
                    if (texture->signed_view) {
                        signed_views[stage] = texture->signed_view;
                        const u32 rgba = (signed_bits >> 1 & 1) | (signed_bits >> 2 & 1) << 1 | (signed_bits >> 3 & 1) << 2 |
                                         (signed_bits & 1) << 3;
                        states[draw.state_index].tex_info[stage][2] |= rgba << 8;
                    }
                } else if (gpu_surface *source = (sampled >> stage) & 1 ? sampled_surface(command.stages[stage]) : nullptr;
                           texture && !texture->volume && source && texture->image == source->color) {
                    end_pass();
                    if (const VkImageView view = sample_copy_view(command_buffer, *source,
                                                                  (command.stages[stage].format >> 8) & 0xff, true,
                                                                  next_draw - 1)) {
                        signed_views[stage] = view;
                        const u32 rgba = (signed_bits >> 1 & 1) | (signed_bits >> 2 & 1) << 1 | (signed_bits >> 3 & 1) << 2 |
                                         (signed_bits & 1) << 3;
                        states[draw.state_index].tex_info[stage][2] |= rgba << 8;
                    } else {
                        report_unmodelled("NVxx renderer", "signed channels of a 16-bit render target");
                    }
                } else if (texture && texture->view) {
                    report_unmodelled("NVxx renderer", texture->volume ? "signed channels of a volume texture"
                                                                        : "signed channels of a depth texture or a zeta buffer read as colour");
                }
            }
            if (gpu_surface *source = (sampled >> stage) & 1 ? sampled_surface(command.stages[stage]) : nullptr;
                source && source == target && texture && !texture->volume && texture->image == source->color) {
                if (blend == NVxx::target_blend::none &&
                    (blend = target_blend_for(command, stage, fragment, blend_kind)) != NVxx::target_blend::none) {
                    blend_stage = stage;
                    views[stage] = white_texture.view;
                    if (blend == NVxx::target_blend::pixel) target->pixel_read = true;
                } else {
                    if (!source->copy || source->copy_drawn != source->drawn) end_pass();
                    if (const VkImageView view = sample_copy_view(command_buffer, *source,
                                                                  (command.stages[stage].format >> 8) & 0xff, false,
                                                                  next_draw - 1)) {
                        views[stage] = view;
                        // Two particles at the least, each a quad into the corner and a quad that reads it.
                        if (command.records >= 16 && !draw.alone && !draw.wrap &&
                            plan_scratch(command, stage, *target, states[draw.state_index].window[0] != 0)) {
                            shift_scratch_reads(draw.vertex_base, stage, target->sixths);
                            scratch_draw = &draw;
                            scratch_stage = stage;
                            draw.alone = true;
                        }
                    }
                }
            }
            if (((sampled >> stage) & 1) && texture && !texture->volume) {
                const NVxx::graphics::tex_stage_t &read = command.stages[stage];
                u32 x = 0, y = 0;
                gpu_surface *source = sampled_surface(read);
                // The larger target it lies in drew its rows since (row_holder): they are the newer pixels.
                if (source && source->row_inner) [[unlikely]]
                    if (gpu_surface *holder = region_surface(read, x, y); holder && holder->drawn > source->drawn)
                        source = nullptr;
                if (source) {
                    // A swizzled texture's coordinates span its 2^u by 2^v texels, of which a target drawn with a
                    // smaller clip covers the top-left corner: the texture reads a copy of the target's image in that
                    // corner of an image of the texture's size. Volvo: Drive for Life draws its 640x480 scene into the
                    // first 320x240 pixels of a 512x256 target and blurs the next frame with it at coordinates up to
                    // 320/512; the target's own image, read so, stretched the scene 512/320 times across (issue 84).
                    if (source != target && texture->image == source->color && views[stage] == texture->view &&
                        !(read.filter >> 28)) {
                        const NVxx::texture_layout layout = NVxx::layout_of(read);
                        if (!NVxx::linear_format((read.format >> 8) & 0xff) &&
                            (layout.width > source->width || layout.height > source->height)) [[unlikely]] {
                            if (region_stale(*source, 0, 0, layout.width, layout.height)) end_pass();
                            if (const VkImageView view = region_copy_view(command_buffer, *source, 0, 0, layout.width,
                                                                          layout.height, layout.color)) {
                                views[stage] = view;
                                states[draw.state_index].tex_info[stage][0] = layout.width;
                                states[draw.state_index].tex_info[stage][1] = layout.height;
                            }
                        } else if (reads_wide(*source, *target, read)) {
                            if (wide_stale(*source)) end_pass();
                            if (const VkImageView view = wide_view(command_buffer, *source, layout.color)) views[stage] = view;
                        } else if (shrink_on && layout.levels < 2 && layout.width == source->width && layout.height == source->height &&
                                   ((source->console_made && source->sixths != scale_one && smooth_read(read)) ||
                                    (shrunk_pass && reads_shrunk(*source, *target, read)))) [[unlikely]] {
                            if (wide_stale(*source)) end_pass();
                            if (const VkImageView view = wide_view(command_buffer, *source, layout.color)) {
                                views[stage] = view;
                                shrunk_stages |= 1u << stage;
                                set_drawn_scale(states[draw.state_index].tex_info[stage], scale_one);
                            }
                        } else if (layout.linear && layout.width <= source->width && layout.height <= source->height &&
                                   (layout.width < source->width || layout.height < source->height)) [[unlikely]] {
                            // A linear texture smaller than the target it was drawn in ends at its own edge, where its
                            // address modes hold or wrap the coordinates, not at the target's: it reads a copy of its
                            // corner. Oddworld: Munch's Oddysee draws its 128x128 shadows with a clip 2048 rows high, and
                            // the ground past one's edge read the black rows under it, a wedge of night by each character.
                            if (region_stale(*source, 0, 0, layout.width, layout.height)) end_pass();
                            if (const VkImageView view = region_copy_view(command_buffer, *source, 0, 0, layout.width,
                                                                          layout.height, layout.color)) {
                                views[stage] = view;
                                states[draw.state_index].tex_info[stage][0] = layout.width;
                                states[draw.state_index].tex_info[stage][1] = layout.height;
                            }
                        }
                    }
                } else if ((source = region_surface(read, x, y))) {
                    const NVxx::texture_layout layout = NVxx::layout_of(read);
                    if (region_stale(*source, x, y, layout.width, layout.height)) end_pass();
                    if (const VkImageView view = region_copy_view(command_buffer, *source, x, y, layout.width,
                                                                  layout.height, layout.color)) {
                        views[stage] = view;
                        set_drawn_scale(states[draw.state_index].tex_info[stage], source->sixths);
                    }
                }
            }
            samplers[stage] = get_sampler(command.stages[stage]);
            if (NVxx::depth_texture_bits((command.stages[stage].format >> 8) & 0xff)) {
                // The image get_texture samples: the one of the texture's size when the address has several.
                const NVxx::texture_layout depth_layout = NVxx::layout_of(command.stages[stage]);
                if (depth_target *source = find_depth_target(command.stages[stage].offset, depth_layout.width,
                                                             depth_layout.height)) {
                    // A linear texture smaller than the image reads a copy of its corner, so its border is its own.
                    if (depth_layout.linear && (depth_layout.width < source->width || depth_layout.height < source->height))
                        [[unlikely]] {
                        if (!source->corner || source->corner_width != depth_layout.width ||
                            source->corner_height != depth_layout.height || source->corner_written != source->written)
                            end_pass();
                        if (depth_corner(command_buffer, *source, depth_layout.width, depth_layout.height)) {
                            views[stage] = source->corner_view;
                            states[draw.state_index].tex_info[stage][0] = depth_layout.width;
                            states[draw.state_index].tex_info[stage][1] = depth_layout.height;
                        }
                    }
                    if (source->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                        end_pass();
                        image_barrier(command_buffer, source->image, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                                      source->layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                    }
                }
            } else if (gpu_surface *source = (sampled >> stage) & 1 ? sampled_surface(command.stages[stage]) : nullptr) {
                if (source != target && source->color_layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                    end_pass();
                    image_barrier(command_buffer, source->color, VK_IMAGE_ASPECT_COLOR_BIT,
                                  source->color_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                }
                // A mipmapped read of a target at another scale than the draw's: its texels a pixel are the console's
                // times the scales' ratio, so its level of detail is offset by the ratio's log2 to take the console's
                // level (Yager's normal map, drawn at the console's size from its height map at the render scale).
                if (source->sixths != target->sixths && ctx->sampler_lod_bias) [[unlikely]] {
                    const auto &read = command.stages[stage];
                    const u32 minify = read.filter >> 16 & 0x3f;
                    if (minify >= 3 && minify <= 6 && NVxx::layout_of(read).levels > 1)
                        samplers[stage] = get_sampler(read, static_cast<i32>(std::lround(
                            256.0 * std::log2(static_cast<f64>(target->sixths) / static_cast<f64>(source->sixths)))));
                }
            }
        }
        // A step of a glow's or a blur's chain, from pictures shrunk to the console's size into a small target (reads_shrunk):
        // each of the card's pixels is what the card makes it, all its finer pixels reading where the card reads (flag bit
        // 25, nvxx_stage.glsl). Read between the shrunk texels instead, each step of a blur softened the picture again
        // (Crash Tag Team Racing's).
        bool console_step = shrunk_pass && shrunk_stages && draw.screen_shape && small_target;
        for (u32 stage = 0; console_step && stage < 4; ++stage)
            if (((sampled & ~shrunk_stages) >> stage & 1) && (command.stages[stage].control0 & (1u << 30)) &&
                sampled_surface(command.stages[stage]))
                console_step = false; // it reads one at the render scale too
        if (small_target && command.rs.color_mask) [[unlikely]] {
            const auto &rs = command.rs;
            const bool whole = flat && command.records == 4 && rs.color_mask == 0x01010101 && !rs.alpha_test_enable &&
                               !rs.depth_test_enable && !rs.stencil_test_enable &&
                               (!rs.blend_enable || (rs.blend_sfactor == 1 && rs.blend_dfactor == 0 &&
                                                     (rs.blend_equation & 0xffff) == 0x8006)) &&
                               spans[0] <= 0.5f && spans[1] <= 0.5f && spans[2] >= static_cast<f32>(target->width) - 0.5f &&
                               spans[3] >= static_cast<f32>(target->height) - 0.5f; // nothing drawn before shows through
            if (console_step) {
                target->console_made = true;
                target->console_pure = target->console_pure || whole;
            } else {
                target->console_made = target->console_made && !whole;
                target->console_pure = false;
            }
        }
        // Above 1x, FILTER's LOD bias with the render scale's (add_scale_lod_biases).
        if (draw.scaled_stages && ctx->sampler_lod_bias && !mirror_pass) [[unlikely]]
            for (u32 stage = 0; stage < 4; ++stage)
                if ((draw.scaled_stages >> stage) & 1) samplers[stage] = get_sampler(command.stages[stage], scale_bias);
        // A target of the console's size reads its textures as at 1x: the nearest filter takes the texel of the console's
        // its coordinate lies in, at that texel's centre, where a finer one's edge lay half a texel off (Need for Speed:
        // Most Wanted's depths packed in colors). So through a filter that takes one texel of a mipmapped texture's first
        // level, the host sampler's choice at 1x (Karaoke Revolution's 128x256 picture shrunk to 64x128).
        if (target->sixths != render_sixths) [[unlikely]]
            for (u32 stage = 0; stage < 4; ++stage) {
                u32 &info = states[draw.state_index].tex_info[stage][2];
                info &= ~stage_finer_mask;
                if (first_level_nearest(command.stages[stage])) info |= stage_nearest;
            }
        std::memcpy(static_cast<u8 *>(state_map) + draw.state_index * state_stride,
                    &states[draw.state_index], sizeof(draw_state_gpu));
        vmaFlushAllocation(allocator, static_cast<VmaAllocation>(state_allocation),
                           draw.state_index * state_stride, sizeof(draw_state_gpu));
        VkDescriptorSet descriptor = make_descriptor(views, volumes, signed_views, samplers);
        // Triangle strips' records in order (nvxx.vert: a vertex's triangles are its neighbours'), found once a draw.
        // An indexed draw's records are its distinct vertices, not the strip's: its neighbours are other triangles'.
        const bool strip_records = draw.assembly == topology::triangles && command.elements.empty() &&
                                   strips_only(command);
        // plan_scratch's: a batch's quads into their slots, then its particles, which read them, into the target.
        const auto draw_scratch = [&](const draw_push &push, u32 state_offset) {
            std::array<VkImageView, 4> slot_views = views;
            slot_views[scratch_stage] = surface_sample_view(scratch.slots, (command.stages[scratch_stage].format >> 8) & 0xff);
            const VkDescriptorSet slot_reads = make_descriptor(slot_views, volumes, signed_views, samplers);
            constexpr VkShaderStageFlags stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
            // The slots lie away from the target's clip edges (nvxx_stage.glsl texture_stage).
            draw_push quads = push;
            quads.edges[0] = quads.edges[1] = -1e9f;
            quads.edges[2] = quads.edges[3] = 1e9f;
            const bool reads_pixel = shader_blends();
            target->drawn = ++draw_serial; // the newest at its address: no pass begun here takes another target's picture
            for (const scratch_batch &batch : scratch.batches) {
                pass_channels |= command.rs.color_mask;
                end_pass();
                vkCmdBindDescriptorSets(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 0, 1, &descriptor, 1, &state_offset);
                if (reads_pixel)
                    if (const VkDescriptorSet pixel = pixel_set_of(scratch.slots))
                        vkCmdBindDescriptorSets(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 2, 1, &pixel, 0, nullptr);
                vkCmdPushConstants(command_buffer, pipeline_layout, stages, 0, offsetof(draw_push, pass_sizes), &quads);
                draw_scratch_quads(command_buffer, *target, batch, draw.first_index, drawn_layout);
                begin_pass(target);
                vkCmdSetViewport(command_buffer, 0, 1, &viewport);
                vkCmdSetScissor(command_buffer, 0, 1, &scissor);
                if (!slot_reads) continue;
                vkCmdBindDescriptorSets(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 0, 1, &slot_reads, 1, &state_offset);
                if (reads_pixel)
                    if (const VkDescriptorSet pixel = pixel_set_of(*target))
                        vkCmdBindDescriptorSets(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 2, 1, &pixel, 0, nullptr);
                vkCmdPushConstants(command_buffer, pipeline_layout, stages, 0, offsetof(draw_push, pass_sizes), &push);
                for (u32 p = batch.first; p < batch.end; ++p)
                    if (const scratch_particle &particle = scratch.particles[p]; particle.read_end > particle.read_first)
                        vkCmdDrawIndexed(command_buffer, (particle.read_end - particle.read_first) * 3, 1,
                                         draw.first_index + particle.read_first * 3, 0, 0);
            }
            // The corner as the card leaves it.
            pass_channels |= command.rs.color_mask;
            end_pass();
            leave_scratch_corner(command_buffer, *target, static_cast<u32>(scratch.particles.size()), target->color, target->color_layout);
            begin_pass(target);
            ++scratch.draws;
        };
        const auto record_draw = [&]<bool odd>() {
            passes[0].rs = command.rs;
            if constexpr (odd) passes[0].flags = passes[0].vertex_base = passes[0].first_vertex = 0;
            if (!command.rs.depth_clamp && (((range_by_pixel || (w_past_far && command.rs.w_buffer)) && draw.assembly != topology::line_quads) || clip_past_buffer(command)))
                passes[0].rs.depth_clamp = 2;
            u32 pass_count = 1;
            const bool two_sided = odd && draw.back_records;
            // Kelvin rasterises each face in its own polygon mode, and with two-sided colours in its own, and a
            // pipeline has one mode.
            const bool by_face = draw.assembly == topology::triangles && shows_both_faces(command.rs) &&
                                 (two_sided || command.rs.front_polygon_mode != command.rs.back_polygon_mode);
            if (by_face) {
                passes[1] = passes[0];
                passes[0].rs.cull_enable = passes[1].rs.cull_enable = 1;
                passes[0].rs.cull_face = 0x0405;
                passes[1].rs.cull_face = 0x0404;
                pass_count = 2;
            }
            const auto back_vertices = [&](draw_pass &pass) {
                const bool back = pass.rs.cull_face == 0x0404;
                pass.vertex_base = back ? draw.back_records : 0;
                pass.first_vertex = back ? static_cast<i32>(draw.back_records) : 0;
            };
            if (two_sided) back_vertices(passes[pass_count - 1]);
            const bool signed_blend = odd && (command.rs.blend_equation & signed_equation);
            // A blender has no signed equation.
            if (signed_blend && command.rs.blend_enable && !shader_blends()) {
                const bool subtracts = command.rs.blend_equation == 0xf005;
                for (u32 pass = 0; pass < pass_count; ++pass) {
                    draw_pass &positive = passes[pass], &negative = passes[pass_count + pass];
                    positive.rs.blend_sfactor = positive.rs.blend_dfactor = 1;
                    negative = positive;
                    positive.rs.blend_equation = (subtracts ? 0x800b : 0x8006) | signed_equation;
                    negative.rs.blend_equation = (subtracts ? 0x8006 : 0x800b) | signed_equation;
                    positive.flags |= 0x8000;
                    negative.flags |= 0x10000;
                    positive.rs.depth_mask = positive.rs.stencil_write_mask = 0;
                }
                pass_count *= 2;
            }
            const bool alike = !odd && draw.assembly != topology::line_quads && pass_count == 1 && !command.count_zpass &&
                               blend == NVxx::target_blend::none &&
                               !work.sampled_targets.empty() && !(sampled & 0xf) && !reads_depth_texture(command);
            const bool one_face = culls_one_face(command), joins = alike && one_face;
            const u32 parts = joins ? 1 : std::max(draw.part_count, 1u);
            for (u32 part = 0, first_index = draw.first_index; part < parts; ++part) {
                u32 index_count = parts > 1 ? batch.parts[draw.first_part + part] : draw.index_count;
                if (!one_face && !by_face) {
                    for (u32 pass = 0; pass < pass_count; ++pass) {
                        passes[pass].rs.cull_face = command.parts[part].cull_face;
                        if (two_sided) back_vertices(passes[pass]);
                    }
                    while (alike && part + 1 < parts && command.parts[part + 1].cull_face == passes[0].rs.cull_face)
                        index_count += batch.parts[draw.first_part + ++part];
                }
                const bool counts = command.count_zpass && !mirror_pass && next_query + eye_layers() <= occlusion_capacity;
                bool counting = false;
                for (u32 pass = 0; pass < pass_count; ++pass) {
                    bool reads = false;
                    VkPipeline pipeline = get_pipeline(passes[pass].rs, draw.assembly, &fragment, blend, &reads,
                                                       !target->pixel_read && !signed_blend);
                    if (!pipeline || !descriptor) continue;
                    begin_pass(target);
                    if (counts && !counting && !(odd && passes[pass].flags & 0x8000)) {
                        vkCmdBeginQuery(command_buffer, occlusion_pool, next_query,
                                        ctx->occlusion_precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
                        counting = true;
                    }
                    if (!in_pass.known || std::memcmp(&in_pass.viewport, &viewport, sizeof viewport)) {
                        vkCmdSetViewport(command_buffer, 0, 1, &viewport);
                        in_pass.viewport = viewport;
                    }
                    if (!in_pass.known || std::memcmp(&in_pass.scissor, &scissor, sizeof scissor)) {
                        vkCmdSetScissor(command_buffer, 0, 1, &scissor);
                        in_pass.scissor = scissor;
                    }
                    if (!in_pass.known || in_pass.pipeline != pipeline) {
                        vkCmdBindPipeline(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
                        in_pass.pipeline = pipeline;
                    }
                    set_raster_state(command_buffer, passes[pass].rs, draw.assembly, blend);
                    const colour_write writing = reads ? writing_of(passes[pass].rs, blend) : colour_write::written;
                    if (reads) {
                        const VkDescriptorSet pixel = pixel_set_of(*target);
                        if (!pixel) continue;
                        before_pixel_read();
                        vkCmdBindDescriptorSets(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 2, 1, &pixel, 0,
                                                nullptr);
                    }
                    const u32 state_offset = static_cast<u32>(draw.state_index * state_stride);
                    vkCmdBindDescriptorSets(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                            pipeline_layout, 0, 1, &descriptor, 1, &state_offset);
                    draw_push push{{static_cast<f32>(image_w * scale_one) / static_cast<f32>(across), static_cast<f32>(image_h * scale_one) / static_cast<f32>(down)}, draw.state_index,
                                   NVxx::zeta_most[(command.surface_state.format >> 4) & 0xf],
                                   draw.assembly == topology::line_quads
                                       ? draw.vertex_base + (odd ? passes[pass].vertex_base : 0) : 0};
                    set_depth(push, command, passes[pass].rs, command_buffer);
                    if constexpr (odd) push.flags |= passes[pass].flags;
                    // Points: SET_POINT_SIZE in eighths of a pixel; a point sprite's texture coordinate 3
                    // runs across it.
                    push.point_size = std::max(1.f, static_cast<f32>(command.raster.point_size) / 8.f * static_cast<f32>(std::max(across, down)) / static_cast<f32>(scale_one));
                    // SET_POINT_PARAMS_ENABLE: each vertex's size from the transform, in surface pixels.
                    if (draw.assembly == topology::points && command.raster.point_params_enable) {
                        push.flags |= 128u;
                        push.point_size = static_cast<f32>(std::max(across, down)) / static_cast<f32>(scale_one);
                    }
                    if (target->sixths != scale_one) {
                        push.flags |= 32u;
                        // Flag bit 23, an upright rectangle covers the card's pixels: not into a multisampled target,
                        // which the card covers sample by sample.
                        const bool whole_pixels = across == sixths && down == sixths;
                        // nvxx.vert: an untextured fill's edges on pixel centres cover those pixels whole.
                        bool textured = false;
                        for (u32 stage = 0; stage < 4; ++stage) textured = textured || (command.stages[stage].control0 & (1u << 30)) != 0;
                        if (console_step) [[unlikely]] push.flags |= 0x2000000u;
                        // A picture drawn from another, one shape of three to six vertices: nvxx.vert pass_coordinates.
                        if (!console_step && !joins && !odd && draw.assembly == topology::triangles && command.parts.empty() &&
                            command.records >= 3 && command.records <= 6 && draw.vertex_base < 1u << 24) {
                            // In a small target, an effect the title builds from its own last one (Knight's Apprentice's
                            // ripples), every such rectangle is a picture.
                            bool pictures = !draw.screen_shape || !whole_pixels || tiny_size(target->width, target->height, 0);
                            push.flags |= command.records << 18;
                            push.line_width = static_cast<f32>(draw.vertex_base); // which only lines have
                            for (u32 stage = 0; stage < 4; ++stage)
                                if (((sampled >> stage) & 1) && (command.stages[stage].control0 & (1u << 30))) {
                                    const auto &info = states[draw.state_index].tex_info[stage];
                                    pictures = true;
                                    push.pass_sizes[stage] = info[0] | info[1] << 16 | (info[2] & 1) << 31 | ((info[2] & stage_nearest) ? 1u << 15 : 0u) |
                                                             ((info[2] & stage_mipmapped) ? 1u << 14 : 0u);
                                    // A picture kept at the console's size has the console's steps in it: Splinter Cell:
                                    // Double Agent lays 64x64 and 32x32 glows over its scene half a texel in.
                                    if (mirror_on) [[unlikely]]
                                        if (const gpu_surface *source = sampled_surface(command.stages[stage]);
                                            source && source->sixths == scale_one)
                                            push.pass_sizes[stage] = 0;
                                    if ((shrunk_stages >> stage) & 1) [[unlikely]] push.pass_sizes[stage] = 0;
                                }
                            // One rectangle of a texture's own texels: a sprite, smoothed inside as before (bit 24), not
                            // read by the card's pixels as a draw of many is (nvxx_stage.glsl).
                            if (!pictures) push.flags = (push.flags & ~0x1c0000u) | 0x1000000u;
                            else if (whole_pixels) push.flags |= 0x800000u;
                        }
                        // Not a picture drawn from another: pass_coordinates places those (Silent Hill 2's pause, a scene's copy).
                        if ((push.flags & 0x1c0000u) == 0u && (!textured || draw.screen_shape)) {
                            push.flags |= 0x200000u;
                            if (!odd && whole_pixels && four_by_four(command, draw)) { // nvxx.vert on_upright_quad
                                push.flags |= 0x800000u;
                                push.line_width = static_cast<f32>(draw.vertex_base);
                            }
                        }
                        // From the clip itself, not the scissor rounded to whole pixels at 5/3.
                        const f32 one = static_cast<f32>(scale_one), half = 0.5f * static_cast<f32>(sixths) / one;
                        const bool clipped = clip.clip_w && clip.clip_h;
                        const f32 right = viewport.width, bottom = viewport.height;
                        push.edges[0] = clipped ? static_cast<f32>(clip.clip_x * across) / one : 0.f;
                        push.edges[1] = clipped ? static_cast<f32>(clip.clip_y * down) / one : 0.f;
                        push.edges[2] = std::min(clipped ? static_cast<f32>((clip.clip_x + clip.clip_w) * across) / one : right, right);
                        push.edges[3] = std::min(clipped ? static_cast<f32>((clip.clip_y + clip.clip_h) * down) / one : bottom, bottom);
                        push.edge_half = half;
                    }
                    // For a w-buffer's depth from the triangle's plane (nvxx.frag pixel_w): the viewport, and
                    // whether the primitive is a filled triangle to make one.
                    if (w_plane) {
                        const auto &rs = passes[pass].rs;
                        const u32 mode = rs.cull_enable && rs.cull_face == 0x0404 ? rs.back_polygon_mode : rs.front_polygon_mode;
                        push.viewport[0] = viewport.width;
                        push.viewport[1] = viewport.height;
                        if (draw.assembly == topology::line_quads ||
                            (draw.assembly == topology::triangles && polygon_mode(mode) == VK_POLYGON_MODE_FILL))
                            push.flags |= 512u;
                    }
                    if (stereo) {
                        const bool flat = flat_2d && !command.rs.depth_test_enable;
                        push.eye_shift = !flat && shown_lately(target->color_offset) ? eye_separation : 0.f;
                        push.convergence = eye_convergence;
                    }
                    // SQUARE_OFFSET_4 (SET_SURFACE_FORMAT bits 15:12 = 2) takes a pixel's samples at its
                    // corner and half a pixel on, not a quarter in.
                    if (((command.surface_state.format >> 12) & 0xf) == 2) push.flags |= 16384u;
                    if (draw.assembly == topology::points && command.raster.point_sprite) push.flags |= 8u;
                    // SET_LINE_WIDTH in eighths of a pixel, one at the least.
                    if (draw.assembly == topology::line_quads) {
                        push.flags |= 64u;
                        push.line_width = std::max(1.f, static_cast<f32>(command.raster.line_width) / 8.f);
                        if (command.raster.line_smooth) push.flags |= 256u;
                    }
                    if (command.raster.shade_mode == 0x1d00)
                        push.flags |= flat_quads_of(command) != NVxx::flat_quads::in_order ? 16u : draw.vertex_base & 1 ? 0x18000010u : 0x8000010u;
                    if (command.raster.affine) push.flags |= 0x4000000u;
                    if (strip_records) push.flags |= 131072u;
                    // A draw with cylinder-wrapped coordinates goes unindexed through its own pipeline (make_state),
                    // its vertex stage taking the records from the indices.
                    if constexpr (odd)
                        if (draw.wrap) {
                            push.vertex_base = passes[pass].vertex_base;
                            push.wrap = draw.wrap;
                            push.wrap_first = first_index;
                        }
                    if (blend != NVxx::target_blend::none) {
                        push.flags |= (blend == NVxx::target_blend::dst_alpha ? 1024u : 0u) |
                                      (blend == NVxx::target_blend::pixel ? 8192u : 0u) | blend_stage << 11;
                        push.target_key = blend_kind;
                    }
                    // SET_BLEND_COLOR, A8R8G8B8, for the CONSTANT_COLOR and CONSTANT_ALPHA factors.
                    const f32 blend_constants[4] = {static_cast<f32>((command.blend_color >> 16) & 0xff) / 255.f,
                                                      static_cast<f32>((command.blend_color >> 8) & 0xff) / 255.f,
                                                      static_cast<f32>(command.blend_color & 0xff) / 255.f,
                                                      static_cast<f32>(command.blend_color >> 24) / 255.f};
                    if (!in_pass.known || std::memcmp(in_pass.blend_constants.data(), blend_constants, sizeof blend_constants)) {
                        vkCmdSetBlendConstants(command_buffer, blend_constants);
                        std::memcpy(in_pass.blend_constants.data(), blend_constants, sizeof blend_constants);
                    }
                    in_pass.known = true;
                    vkCmdPushConstants(command_buffer, pipeline_layout,
                                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                       0, push.flags & 0x1c0000u ? sizeof(push) : offsetof(draw_push, pass_sizes), &push);
                    if (draw.assembly == topology::line_quads)
                        vkCmdDraw(command_buffer, index_count, 1, first_index, 0);
                    else if (joins)
                        run = {&command, target, writing, first_index, index_count, four_by_four(command, draw), draw.vertex_base};
                    else if (odd && draw.wrap)
                        vkCmdDraw(command_buffer, index_count, 1, first_index, 0);
                    else if (odd && scratch_draw == &draw) [[unlikely]]
                        draw_scratch(push, state_offset);
                    else
                        vkCmdDrawIndexed(command_buffer, index_count, 1, first_index, odd ? passes[pass].first_vertex : 0, 0);
                    drew(command, target, writing);
                }
                if (counting) {
                    vkCmdEndQuery(command_buffer, occlusion_pool, next_query);
                    report_steps.push_back({report_step::kind::samples, next_query, target->sixths * target->sixths,
                                            eye_layers()});
                    next_query += eye_layers();
                }
                first_index += index_count;
            }
        };
        // Back faces' vertices, a signed blend or pulled elements: the rest are recorded with none of them in mind.
        if (draw.alone | (fragment.words[41] & signed_bit)) record_draw.template operator()<true>();
        else record_draw.template operator()<false>();
    }
    mirror_pass = false;
    twin_reads = twin_read::none;
    end_run();
    end_pass();
    batch_vertex_set = VK_NULL_HANDLE;
    bounds_command = VK_NULL_HANDLE;
    if (bounds_recorded) {
        VkMemoryBarrier bounded{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        bounded.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        bounded.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(before, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
                             &bounded, 0, nullptr, 0, nullptr);
    }

    if (finish) (this->*finish)(work, command_buffer);
    recording_render = false;
    VkCommandBuffer uploads = upload_command;
    upload_command = nullptr;
    if (timing_pool) {
        vkCmdWriteTimestamp(command_buffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timing_pool, 1);
        timing_pending = true;
    }
    if (busy_slot != ~0u)
        vkCmdWriteTimestamp(command_buffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, busy_pool, busy_slot * 4 + 3);
    submit(command_buffer, uploads, std::move(render_ready), before);
    render_ready = nullptr;
    for (const auto &key : ring_staged)
        if (auto found = textures.find(key); found != textures.end()) found->second.staged_bytes = 0;
    ring_staged.clear();
    if (vertex_check) {
        finish_render();
        if (!draws.empty()) compare_vertices(draws);
    }
}

void NVxx_renderer::teardown() {
    if (!ctx) return;
    // Those being built are finished, as a driver's compiler cannot be stopped; the rest are no longer wanted.
    if (prebuild) prebuild->next.store(prebuild->jobs.size());
    adopt_prebuild();
    finish_render();
    vkDeviceWaitIdle(ctx->device);
    ready_work.clear();
    destroy_ring(staging_ring);
    destroy_ring(decode_ring);
    for (VkFence fence : spare_fences) vkDestroyFence(ctx->device, fence, nullptr);
    spare_fences.clear();
    for (auto &readback : spare_readbacks)
        vmaDestroyBuffer(allocator, readback.buffer, static_cast<VmaAllocation>(readback.allocation));
    spare_readbacks.clear();
    for (auto &slot : displays) destroy_display(slot);
    if (display_pipeline) vkDestroyPipeline(ctx->device, display_pipeline, nullptr);
    if (display_pipeline_layout) vkDestroyPipelineLayout(ctx->device, display_pipeline_layout, nullptr);
    if (display_pool) vkDestroyDescriptorPool(ctx->device, display_pool, nullptr);
    if (display_layout) vkDestroyDescriptorSetLayout(ctx->device, display_layout, nullptr);
    if (display_vertex) vkDestroyShaderModule(ctx->device, display_vertex, nullptr);
    if (display_fragment) vkDestroyShaderModule(ctx->device, display_fragment, nullptr);
    if (display_sampler) vkDestroySampler(ctx->device, display_sampler, nullptr);
    if (display_blank_view) vkDestroyImageView(ctx->device, display_blank_view, nullptr);
    if (display_blank) vmaDestroyImage(allocator, display_blank, static_cast<VmaAllocation>(display_blank_allocation));
    if (timing_pool) vkDestroyQueryPool(ctx->device, timing_pool, nullptr);
    if (busy_pool) vkDestroyQueryPool(ctx->device, busy_pool, nullptr);
    stop_fixed();
    stop_compiler();
    close_shader_pack();
    close_pipeline_cache();
    for (auto &[key, pipeline] : pipelines)
        vkDestroyPipeline(ctx->device, pipeline, nullptr);
    pipelines.clear();
    for (VkPipeline pipeline : clear_pipelines)
        if (pipeline) vkDestroyPipeline(ctx->device, pipeline, nullptr);
    if (clear_layout) vkDestroyPipelineLayout(ctx->device, clear_layout, nullptr);
    if (clear_vertex) vkDestroyShaderModule(ctx->device, clear_vertex, nullptr);
    if (clear_fragment) vkDestroyShaderModule(ctx->device, clear_fragment, nullptr);
    for (VkPipeline pipeline : {blit_pipeline, zeta_colour_pipeline[0], zeta_colour_pipeline[1], colour_zeta_depth_pipeline[0],
                                colour_zeta_depth_pipeline[1], colour_zeta_stencil_pipeline, zeta_y16_pipeline[0],
                                zeta_y16_pipeline[1], zeta_form_pipeline[0], zeta_form_pipeline[1], zeta_form_pipeline[2],
                                zeta_form_pipeline[3]})
        if (pipeline) vkDestroyPipeline(ctx->device, pipeline, nullptr);
    if (zeta_layout) vkDestroyPipelineLayout(ctx->device, zeta_layout, nullptr);
    if (zeta_set_layout) vkDestroyDescriptorSetLayout(ctx->device, zeta_set_layout, nullptr);
    if (zeta_sampler) vkDestroySampler(ctx->device, zeta_sampler, nullptr);
    if (blit_fragment) vkDestroyShaderModule(ctx->device, blit_fragment, nullptr);
    if (zeta_colour_fragment) vkDestroyShaderModule(ctx->device, zeta_colour_fragment, nullptr);
    if (colour_zeta_fragment) vkDestroyShaderModule(ctx->device, colour_zeta_fragment, nullptr);
    if (zeta_y16_fragment) vkDestroyShaderModule(ctx->device, zeta_y16_fragment, nullptr);
    if (zeta_form_fragment) vkDestroyShaderModule(ctx->device, zeta_form_fragment, nullptr);
    for (auto &[key, texture] : textures) destroy_texture(texture);
    textures.clear();
    for (auto &[key, version] : kept_versions) destroy_texture(version.texture);
    kept_versions.clear();
    kept_version_bytes = 0;
    switched_content.clear();
    for (auto &[key, sampler] : samplers) vkDestroySampler(ctx->device, sampler, nullptr);
    samplers.clear();
    destroy_texture(white_texture);
    destroy_texture(white_volume);
    for (auto &[key, surface] : surfaces) destroy_surface(surface);
    destroy_surface(scanout);
    surfaces.clear();
    last_surface = nullptr;
    destroy_mip_chains();
    destroy_cube_images();
    for (auto &[key, depth] : depth_targets) destroy_depth(depth);
    depth_targets.clear();
    release_compose();
    drop_composed_textures();
    if (overlay_check)
        std::fprintf(stderr, "\n[overlay-check] %llu compared, %llu differed\n", static_cast<unsigned long long>(overlay_checked),
                     static_cast<unsigned long long>(overlay_mismatches));
    collect_retired();
    destroy_spare_images();
    for (auto &made : spare_composes) vmaDestroyBuffer(allocator, made.buffer, static_cast<VmaAllocation>(made.allocation));
    spare_composes.clear();
    destroy_frame_resources();
    for (auto &saved : frame_sets) {
        exchange_frame(saved);
        destroy_frame_resources();
    }
    frame_sets.clear();
    if (index_check)
        std::fprintf(stderr, "\n[index-check] %llu indices compared, %llu differ\n", static_cast<unsigned long long>(index_checked),
                     static_cast<unsigned long long>(index_mismatches));
    if (raw_pipeline) vkDestroyPipeline(ctx->device, raw_pipeline, nullptr);
    if (raw_shader) vkDestroyShaderModule(ctx->device, raw_shader, nullptr);
#if defined(NVXX_KEPT_VERTICES)
    if (gather_pipeline) vkDestroyPipeline(ctx->device, gather_pipeline, nullptr);
    if (gather_shader) vkDestroyShaderModule(ctx->device, gather_shader, nullptr);
#endif
    if (index_pipeline) vkDestroyPipeline(ctx->device, index_pipeline, nullptr);
    if (index_layout) vkDestroyPipelineLayout(ctx->device, index_layout, nullptr);
    if (index_shader) vkDestroyShaderModule(ctx->device, index_shader, nullptr);
    if (decode_pipeline) vkDestroyPipeline(ctx->device, decode_pipeline, nullptr);
    if (decode_layout) vkDestroyPipelineLayout(ctx->device, decode_layout, nullptr);
    if (decode_set_layout) vkDestroyDescriptorSetLayout(ctx->device, decode_set_layout, nullptr);
    if (decode_shader) vkDestroyShaderModule(ctx->device, decode_shader, nullptr);
    if (decode_pool) vkDestroyDescriptorPool(ctx->device, decode_pool, nullptr);
    if (overlay_pipeline) vkDestroyPipeline(ctx->device, overlay_pipeline, nullptr);
    if (overlay_layout) vkDestroyPipelineLayout(ctx->device, overlay_layout, nullptr);
    if (overlay_set_layout) vkDestroyDescriptorSetLayout(ctx->device, overlay_set_layout, nullptr);
    if (overlay_shader) vkDestroyShaderModule(ctx->device, overlay_shader, nullptr);
    if (overlay_pool) vkDestroyDescriptorPool(ctx->device, overlay_pool, nullptr);
    if (copy_box_pipeline && (copy_box_check || test_env("NVXX_COPY_BOX_STATS"))) {
        vmaInvalidateAllocation(allocator, static_cast<VmaAllocation>(copy_boxes.allocation), 0, VK_WHOLE_SIZE);
        const u32 apart = static_cast<const u32 *>(copy_boxes.map)[copy_box_slots * 8];
        std::fprintf(stderr, "\n[copy-box] %llu copies by box, whole: %llu first, %llu not bounded, %llu other writes, %llu across batches, %llu other; checked %llu, %u pixels apart\n",
                     static_cast<unsigned long long>(box_copies), static_cast<unsigned long long>(whole_copies[0]),
                     static_cast<unsigned long long>(whole_copies[1]), static_cast<unsigned long long>(whole_copies[2]),
                     static_cast<unsigned long long>(whole_copies[3]), static_cast<unsigned long long>(whole_copies[4]),
                     static_cast<unsigned long long>(box_checks), apart);
    }
    if (copy_box_pipeline) vkDestroyPipeline(ctx->device, copy_box_pipeline, nullptr);
    if (copy_bounds_pipeline) vkDestroyPipeline(ctx->device, copy_bounds_pipeline, nullptr);
    destroy_scratch();
    if (copy_box_layout) vkDestroyPipelineLayout(ctx->device, copy_box_layout, nullptr);
    if (copy_bounds_layout) vkDestroyPipelineLayout(ctx->device, copy_bounds_layout, nullptr);
    if (copy_box_pool) vkDestroyDescriptorPool(ctx->device, copy_box_pool, nullptr);
    if (copy_box_set_layout) vkDestroyDescriptorSetLayout(ctx->device, copy_box_set_layout, nullptr);
    if (copy_bounds_set_layout) vkDestroyDescriptorSetLayout(ctx->device, copy_bounds_set_layout, nullptr);
    if (copy_box_shader) vkDestroyShaderModule(ctx->device, copy_box_shader, nullptr);
    if (copy_bounds_shader) vkDestroyShaderModule(ctx->device, copy_bounds_shader, nullptr);
    destroy_buffer(copy_boxes);
    if (transform_pipeline) vkDestroyPipeline(ctx->device, transform_pipeline, nullptr);
    if (general_transform_pipeline) vkDestroyPipeline(ctx->device, general_transform_pipeline, nullptr);
    if (transform_layout) vkDestroyPipelineLayout(ctx->device, transform_layout, nullptr);
    if (transform_shader) vkDestroyShaderModule(ctx->device, transform_shader, nullptr);
    if (general_transform_shader) vkDestroyShaderModule(ctx->device, general_transform_shader, nullptr);
    for (const VkShaderModule module : transform_specialized_shaders)
        if (module) vkDestroyShaderModule(ctx->device, module, nullptr);
    if (vertex_layout) vkDestroyDescriptorSetLayout(ctx->device, vertex_layout, nullptr);
    if (pipeline_layout) vkDestroyPipelineLayout(ctx->device, pipeline_layout, nullptr);
    if (descriptor_layout) vkDestroyDescriptorSetLayout(ctx->device, descriptor_layout, nullptr);
    for (VkDescriptorPool pool : pixel_pools) vkDestroyDescriptorPool(ctx->device, pool, nullptr);
    pixel_pools.clear();
    if (pixel_layout) vkDestroyDescriptorSetLayout(ctx->device, pixel_layout, nullptr);
    pixel_layout = {};
    if (vertex_shader) vkDestroyShaderModule(ctx->device, vertex_shader, nullptr);
    for (VkShaderModule module : {plane_vertex_shader, depth_plane_fragment_shader, blend_depth_plane_fragment_shader,
                                  reads_depth_plane_fragment_shader, wrap_vertex_shader, plane_wrap_vertex_shader})
        if (module) vkDestroyShaderModule(ctx->device, module, nullptr);
    plane_vertex_shader = depth_plane_fragment_shader = blend_depth_plane_fragment_shader = reads_depth_plane_fragment_shader = {};
    wrap_vertex_shader = plane_wrap_vertex_shader = {};
    if (fragment_shader) vkDestroyShaderModule(ctx->device, fragment_shader, nullptr);
    if (depth_fragment_shader) vkDestroyShaderModule(ctx->device, depth_fragment_shader, nullptr);
    if (blend_fragment_shader) vkDestroyShaderModule(ctx->device, blend_fragment_shader, nullptr);
    for (auto *modules : {uber_shaders.data(), dual_shaders.data()})
        for (u32 n = 0; n < (modules == uber_shaders.data() ? uber_shaders.size() : dual_shaders.size()); ++n)
            if (modules[n]) vkDestroyShaderModule(ctx->device, std::exchange(modules[n], VkShaderModule{}), nullptr);
    if (blend_depth_fragment_shader) vkDestroyShaderModule(ctx->device, blend_depth_fragment_shader, nullptr);
    for (VkShaderModule module : {reads_fragment_shader, reads_depth_fragment_shader})
        if (module) vkDestroyShaderModule(ctx->device, module, nullptr);
    reads_fragment_shader = reads_depth_fragment_shader = {};
    destroy_buffer(far_reads);
#if defined(NVXX_KEPT_VERTICES)
    destroy_buffer(raw_arena);
    raw_ring.clear();
#endif
    if (command_pool) vkDestroyCommandPool(ctx->device, command_pool, nullptr);
    for (auto &[type, pool] : target_pools)
        if (pool) vmaDestroyPool(allocator, pool);
    target_pools.clear();
    for (auto &[type, pool] : texture_pools)
        if (pool) vmaDestroyPool(allocator, pool);
    texture_pools.clear();
    if (allocator) vmaDestroyAllocator(allocator);
    *this = {};
}
#endif
