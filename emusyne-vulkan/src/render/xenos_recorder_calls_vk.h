#pragma once
// vkCmd* for the Xenos renderer's source, which includes this after every other header: on a command buffer being recorded each
// goes to its recorder (xenos_recorder_vk.h), on any other to the driver.
#include "render/xenos_recorder_vk.h"

namespace command_recording {
// The recorders at work, one a renderer (an inspector's beside the machine's, at most).
inline std::array<std::atomic<command_recorder *>, 4> active{};
inline command_recorder *of(VkCommandBuffer cb) {
    for (const auto &r : active)
        if (command_recorder *at = r.load(std::memory_order_relaxed); at && at->records(cb)) return at;
    return nullptr;
}
inline bool add(command_recorder *r) {
    for (auto &a : active)
        if (command_recorder *none = nullptr; a.compare_exchange_strong(none, r)) return true;
    return false;
}
inline void remove(command_recorder *r) {
    for (auto &a : active)
        if (command_recorder *mine = r; a.compare_exchange_strong(mine, nullptr)) return;
}

inline void end_command_buffer(VkCommandBuffer cb) {
    if (auto *r = of(cb)) return r->put([](VkCommandBuffer to) { vkEndCommandBuffer(to); });
    vkEndCommandBuffer(cb);
}
// A pipeline whose dynamic state is not the draws' was bound: theirs is set again after it.
inline void forget_state(VkCommandBuffer cb) {
    if (auto *r = of(cb)) r->forget_state();
}
inline void bind_pipeline(VkCommandBuffer cb, VkPipelineBindPoint point, VkPipeline p) {
    if (auto *r = of(cb)) {
        if (point == VK_PIPELINE_BIND_POINT_GRAPHICS) {
            if (r->state.pipeline == p) return;
            r->state.pipeline = p;
        }
        return r->put([=](VkCommandBuffer to) { vkCmdBindPipeline(to, point, p); });
    }
    vkCmdBindPipeline(cb, point, p);
}
inline void bind_descriptor_sets(VkCommandBuffer cb, VkPipelineBindPoint point, VkPipelineLayout layout, u32 first, u32 count, const VkDescriptorSet *sets,
                                 u32 offset_count, const u32 *offsets) {
    if (auto *r = of(cb)) {
        if (count <= 2 && offset_count <= 1) {
            const std::array<VkDescriptorSet, 2> s{sets[0], count > 1 ? sets[1] : VkDescriptorSet{}};
            const u32 o = offset_count ? offsets[0] : 0;
            return r->put([=](VkCommandBuffer to) { vkCmdBindDescriptorSets(to, point, layout, first, count, s.data(), offset_count, &o); });
        }
        const auto *s = r->keep(sets, count);
        const u32 *o = r->keep(offsets, offset_count);
        return r->put([=](VkCommandBuffer to) { vkCmdBindDescriptorSets(to, point, layout, first, count, s, offset_count, o); });
    }
    vkCmdBindDescriptorSets(cb, point, layout, first, count, sets, offset_count, offsets);
}
inline void push_constants(VkCommandBuffer cb, VkPipelineLayout layout, VkShaderStageFlags stages, u32 offset, u32 size, const void *data) {
    if (auto *r = of(cb)) {
        const u8 *d = r->keep(static_cast<const u8 *>(data), size);
        return r->put([=](VkCommandBuffer to) { vkCmdPushConstants(to, layout, stages, offset, size, d); });
    }
    vkCmdPushConstants(cb, layout, stages, offset, size, data);
}
inline void copy_buffer(VkCommandBuffer cb, VkBuffer from, VkBuffer into, u32 count, const VkBufferCopy *regions) {
    if (auto *r = of(cb)) {
        const auto *g = r->keep(regions, count);
        return r->put([=](VkCommandBuffer to) { vkCmdCopyBuffer(to, from, into, count, g); });
    }
    vkCmdCopyBuffer(cb, from, into, count, regions);
}
inline void end_render_pass(VkCommandBuffer cb) {
    if (auto *r = of(cb)) return r->put([](VkCommandBuffer to) { vkCmdEndRenderPass(to); });
    vkCmdEndRenderPass(cb);
}
inline void begin_render_pass(VkCommandBuffer cb, const VkRenderPassBeginInfo *info, VkSubpassContents contents) {
    if (auto *r = of(cb); r && !info->pNext) {
        VkRenderPassBeginInfo i = *info;
        i.pClearValues = r->keep(info->pClearValues, info->clearValueCount);
        return r->put([=](VkCommandBuffer to) { vkCmdBeginRenderPass(to, &i, contents); });
    } else if (r) {
        std::abort(); // (a chain is not kept: none of ours has one)
    }
    vkCmdBeginRenderPass(cb, info, contents);
}
inline void pipeline_barrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkDependencyFlags flags, u32 memory_count,
                             const VkMemoryBarrier *memory, u32 buffer_count, const VkBufferMemoryBarrier *buffers, u32 image_count,
                             const VkImageMemoryBarrier *images) {
    if (auto *r = of(cb)) {
        const auto *m = r->keep(memory, memory_count);
        const auto *b = r->keep(buffers, buffer_count);
        const auto *i = r->keep(images, image_count);
        return r->put([=](VkCommandBuffer to) { vkCmdPipelineBarrier(to, src, dst, flags, memory_count, m, buffer_count, b, image_count, i); });
    }
    vkCmdPipelineBarrier(cb, src, dst, flags, memory_count, memory, buffer_count, buffers, image_count, images);
}
inline void dispatch(VkCommandBuffer cb, u32 x, u32 y, u32 z) {
    if (auto *r = of(cb)) return r->put([=](VkCommandBuffer to) { vkCmdDispatch(to, x, y, z); });
    vkCmdDispatch(cb, x, y, z);
}
inline void copy_image_to_buffer(VkCommandBuffer cb, VkImage image, VkImageLayout layout, VkBuffer into, u32 count, const VkBufferImageCopy *regions) {
    if (auto *r = of(cb)) {
        const auto *g = r->keep(regions, count);
        return r->put([=](VkCommandBuffer to) { vkCmdCopyImageToBuffer(to, image, layout, into, count, g); });
    }
    vkCmdCopyImageToBuffer(cb, image, layout, into, count, regions);
}
inline void copy_buffer_to_image(VkCommandBuffer cb, VkBuffer from, VkImage image, VkImageLayout layout, u32 count, const VkBufferImageCopy *regions) {
    if (auto *r = of(cb)) {
        const auto *g = r->keep(regions, count);
        return r->put([=](VkCommandBuffer to) { vkCmdCopyBufferToImage(to, from, image, layout, count, g); });
    }
    vkCmdCopyBufferToImage(cb, from, image, layout, count, regions);
}
inline void copy_image(VkCommandBuffer cb, VkImage from, VkImageLayout from_layout, VkImage into, VkImageLayout into_layout, u32 count, const VkImageCopy *regions) {
    if (auto *r = of(cb)) {
        const auto *g = r->keep(regions, count);
        return r->put([=](VkCommandBuffer to) { vkCmdCopyImage(to, from, from_layout, into, into_layout, count, g); });
    }
    vkCmdCopyImage(cb, from, from_layout, into, into_layout, count, regions);
}
inline void resolve_image(VkCommandBuffer cb, VkImage from, VkImageLayout from_layout, VkImage into, VkImageLayout into_layout, u32 count,
                          const VkImageResolve *regions) {
    if (auto *r = of(cb)) {
        const auto *g = r->keep(regions, count);
        return r->put([=](VkCommandBuffer to) { vkCmdResolveImage(to, from, from_layout, into, into_layout, count, g); });
    }
    vkCmdResolveImage(cb, from, from_layout, into, into_layout, count, regions);
}
inline void write_timestamp(VkCommandBuffer cb, VkPipelineStageFlagBits stage, VkQueryPool pool, u32 query) {
    if (auto *r = of(cb)) return r->put([=](VkCommandBuffer to) { vkCmdWriteTimestamp(to, stage, pool, query); });
    vkCmdWriteTimestamp(cb, stage, pool, query);
}
inline void reset_query_pool(VkCommandBuffer cb, VkQueryPool pool, u32 first, u32 count) {
    if (auto *r = of(cb)) return r->put([=](VkCommandBuffer to) { vkCmdResetQueryPool(to, pool, first, count); });
    vkCmdResetQueryPool(cb, pool, first, count);
}
inline void begin_query(VkCommandBuffer cb, VkQueryPool pool, u32 query, VkQueryControlFlags flags) {
    if (auto *r = of(cb)) return r->put([=](VkCommandBuffer to) { vkCmdBeginQuery(to, pool, query, flags); });
    vkCmdBeginQuery(cb, pool, query, flags);
}
inline void end_query(VkCommandBuffer cb, VkQueryPool pool, u32 query) {
    if (auto *r = of(cb)) return r->put([=](VkCommandBuffer to) { vkCmdEndQuery(to, pool, query); });
    vkCmdEndQuery(cb, pool, query);
}
inline void copy_query_results(VkCommandBuffer cb, VkQueryPool pool, u32 first, u32 count, VkBuffer into, VkDeviceSize offset, VkDeviceSize stride,
                               VkQueryResultFlags flags) {
    if (auto *r = of(cb)) return r->put([=](VkCommandBuffer to) { vkCmdCopyQueryPoolResults(to, pool, first, count, into, offset, stride, flags); });
    vkCmdCopyQueryPoolResults(cb, pool, first, count, into, offset, stride, flags);
}
inline void draw(VkCommandBuffer cb, u32 vertices, u32 instances, u32 first, u32 first_instance) {
    if (auto *r = of(cb)) return r->put([=](VkCommandBuffer to) { vkCmdDraw(to, vertices, instances, first, first_instance); });
    vkCmdDraw(cb, vertices, instances, first, first_instance);
}
inline void draw_indexed(VkCommandBuffer cb, u32 indices, u32 instances, u32 first, i32 vertex, u32 first_instance) {
    if (auto *r = of(cb)) return r->put([=](VkCommandBuffer to) { vkCmdDrawIndexed(to, indices, instances, first, vertex, first_instance); });
    vkCmdDrawIndexed(cb, indices, instances, first, vertex, first_instance);
}
inline void bind_index_buffer(VkCommandBuffer cb, VkBuffer buffer, VkDeviceSize offset, VkIndexType type) {
    if (auto *r = of(cb)) {
        if (!offset && type == VK_INDEX_TYPE_UINT32) {
            if (r->state.indices == buffer) return;
            r->state.indices = buffer;
        } else r->state.indices = VK_NULL_HANDLE;
        return r->put([=](VkCommandBuffer to) { vkCmdBindIndexBuffer(to, buffer, offset, type); });
    }
    vkCmdBindIndexBuffer(cb, buffer, offset, type);
}
inline void clear_color_image(VkCommandBuffer cb, VkImage image, VkImageLayout layout, const VkClearColorValue *color, u32 count, const VkImageSubresourceRange *ranges) {
    if (auto *r = of(cb)) {
        const auto *g = r->keep(ranges, count);
        return r->put([=, c = *color](VkCommandBuffer to) { vkCmdClearColorImage(to, image, layout, &c, count, g); });
    }
    vkCmdClearColorImage(cb, image, layout, color, count, ranges);
}
inline void clear_depth_image(VkCommandBuffer cb, VkImage image, VkImageLayout layout, const VkClearDepthStencilValue *value, u32 count,
                              const VkImageSubresourceRange *ranges) {
    if (auto *r = of(cb)) {
        const auto *g = r->keep(ranges, count);
        return r->put([=, v = *value](VkCommandBuffer to) { vkCmdClearDepthStencilImage(to, image, layout, &v, count, g); });
    }
    vkCmdClearDepthStencilImage(cb, image, layout, value, count, ranges);
}
inline void clear_attachments(VkCommandBuffer cb, u32 count, const VkClearAttachment *attachments, u32 rect_count, const VkClearRect *rects) {
    if (auto *r = of(cb)) {
        const auto *a = r->keep(attachments, count);
        const auto *t = r->keep(rects, rect_count);
        return r->put([=](VkCommandBuffer to) { vkCmdClearAttachments(to, count, a, rect_count, t); });
    }
    vkCmdClearAttachments(cb, count, attachments, rect_count, rects);
}
inline void update_buffer(VkCommandBuffer cb, VkBuffer into, VkDeviceSize offset, VkDeviceSize size, const void *data) {
    if (auto *r = of(cb)) {
        const u8 *d = r->keep(static_cast<const u8 *>(data), size);
        return r->put([=](VkCommandBuffer to) { vkCmdUpdateBuffer(to, into, offset, size, d); });
    }
    vkCmdUpdateBuffer(cb, into, offset, size, data);
}
inline void fill_buffer(VkCommandBuffer cb, VkBuffer into, VkDeviceSize offset, VkDeviceSize size, u32 data) {
    if (auto *r = of(cb)) return r->put([=](VkCommandBuffer to) { vkCmdFillBuffer(to, into, offset, size, data); });
    vkCmdFillBuffer(cb, into, offset, size, data);
}

// ---- State ----
inline void set_viewport(VkCommandBuffer cb, u32 first, u32 count, const VkViewport *viewports) {
    if (auto *r = of(cb); r && !first && count == 1) {
        auto &s = r->state;
        if (s.viewport_set && !std::memcmp(&s.viewport, viewports, sizeof s.viewport)) return;
        s.viewport_set = true, s.viewport = *viewports;
        return r->put([v = *viewports](VkCommandBuffer to) { vkCmdSetViewport(to, 0, 1, &v); });
    } else if (r) std::abort();
    vkCmdSetViewport(cb, first, count, viewports);
}
inline void set_scissor(VkCommandBuffer cb, u32 first, u32 count, const VkRect2D *rects) {
    if (auto *r = of(cb); r && !first && count == 1) {
        auto &s = r->state;
        if (s.scissor_set && !std::memcmp(&s.scissor, rects, sizeof s.scissor)) return;
        s.scissor_set = true, s.scissor = *rects;
        return r->put([v = *rects](VkCommandBuffer to) { vkCmdSetScissor(to, 0, 1, &v); });
    } else if (r) std::abort();
    vkCmdSetScissor(cb, first, count, rects);
}
inline void set_blend_constants(VkCommandBuffer cb, const float *constants) {
    if (auto *r = of(cb)) {
        auto &s = r->state;
        if (s.blend_set && !std::memcmp(s.blend.data(), constants, sizeof s.blend)) return;
        s.blend_set = true, std::memcpy(s.blend.data(), constants, sizeof s.blend);
        return r->put([v = s.blend](VkCommandBuffer to) { vkCmdSetBlendConstants(to, v.data()); });
    }
    vkCmdSetBlendConstants(cb, constants);
}
inline void set_depth_bias(VkCommandBuffer cb, float constant, float clamp, float slope) {
    if (auto *r = of(cb)) {
        auto &s = r->state;
        const std::array<float, 3> v{constant, clamp, slope};
        if (s.bias_set && !std::memcmp(s.bias.data(), v.data(), sizeof v)) return;
        s.bias_set = true, s.bias = v;
        return r->put([v](VkCommandBuffer to) { vkCmdSetDepthBias(to, v[0], v[1], v[2]); });
    }
    vkCmdSetDepthBias(cb, constant, clamp, slope);
}
// Whether a stencil value (0 reference, 1 compare mask, 2 write mask) is new for some of `faces`; noted.
inline bool stencil_new(command_recorder &r, u32 what, VkStencilFaceFlags faces, u32 value) {
    bool changed = false;
    for (u32 f = 0; f < 2; ++f) {
        if (!(faces >> f & 1)) continue;
        changed |= !(r.state.stencil_set[what] >> f & 1) || r.state.stencil[what][f] != value;
        r.state.stencil_set[what] |= static_cast<u8>(1u << f), r.state.stencil[what][f] = value;
    }
    return changed;
}
inline void set_stencil_reference(VkCommandBuffer cb, VkStencilFaceFlags faces, u32 value) {
    if (auto *r = of(cb)) {
        if (stencil_new(*r, 0, faces, value)) r->put([=](VkCommandBuffer to) { vkCmdSetStencilReference(to, faces, value); });
        return;
    }
    vkCmdSetStencilReference(cb, faces, value);
}
inline void set_stencil_compare_mask(VkCommandBuffer cb, VkStencilFaceFlags faces, u32 value) {
    if (auto *r = of(cb)) {
        if (stencil_new(*r, 1, faces, value)) r->put([=](VkCommandBuffer to) { vkCmdSetStencilCompareMask(to, faces, value); });
        return;
    }
    vkCmdSetStencilCompareMask(cb, faces, value);
}
inline void set_stencil_write_mask(VkCommandBuffer cb, VkStencilFaceFlags faces, u32 value) {
    if (auto *r = of(cb)) {
        if (stencil_new(*r, 2, faces, value)) r->put([=](VkCommandBuffer to) { vkCmdSetStencilWriteMask(to, faces, value); });
        return;
    }
    vkCmdSetStencilWriteMask(cb, faces, value);
}
} // namespace command_recording

#define vkEndCommandBuffer command_recording::end_command_buffer
#define vkCmdBindPipeline command_recording::bind_pipeline
#define vkCmdBindDescriptorSets command_recording::bind_descriptor_sets
#define vkCmdPushConstants command_recording::push_constants
#define vkCmdCopyBuffer command_recording::copy_buffer
#define vkCmdEndRenderPass command_recording::end_render_pass
#define vkCmdBeginRenderPass command_recording::begin_render_pass
#define vkCmdPipelineBarrier command_recording::pipeline_barrier
#define vkCmdDispatch command_recording::dispatch
#define vkCmdCopyImageToBuffer command_recording::copy_image_to_buffer
#define vkCmdCopyBufferToImage command_recording::copy_buffer_to_image
#define vkCmdCopyImage command_recording::copy_image
#define vkCmdResolveImage command_recording::resolve_image
#define vkCmdWriteTimestamp command_recording::write_timestamp
#define vkCmdResetQueryPool command_recording::reset_query_pool
#define vkCmdBeginQuery command_recording::begin_query
#define vkCmdEndQuery command_recording::end_query
#define vkCmdCopyQueryPoolResults command_recording::copy_query_results
#define vkCmdDraw command_recording::draw
#define vkCmdDrawIndexed command_recording::draw_indexed
#define vkCmdBindIndexBuffer command_recording::bind_index_buffer
#define vkCmdClearColorImage command_recording::clear_color_image
#define vkCmdClearDepthStencilImage command_recording::clear_depth_image
#define vkCmdClearAttachments command_recording::clear_attachments
#define vkCmdUpdateBuffer command_recording::update_buffer
#define vkCmdFillBuffer command_recording::fill_buffer
#define vkCmdSetViewport command_recording::set_viewport
#define vkCmdSetScissor command_recording::set_scissor
#define vkCmdSetBlendConstants command_recording::set_blend_constants
#define vkCmdSetDepthBias command_recording::set_depth_bias
#define vkCmdSetStencilReference command_recording::set_stencil_reference
#define vkCmdSetStencilCompareMask command_recording::set_stencil_compare_mask
#define vkCmdSetStencilWriteMask command_recording::set_stencil_write_mask
