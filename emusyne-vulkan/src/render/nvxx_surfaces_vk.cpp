#include "render/nvxx_renderer_vk.h"
#include "helpers/report_unmodelled.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <tuple>
#include <chrono>
#include <cstring>

#include "render/vk_context.h"
#include "component/gpu/nvxx/texture/format.h"
#include "vma/vk_mem_alloc.h"
#include "helpers/render_census.h"

NVxx_renderer::gpu_surface *NVxx_renderer::get_surface(
    const NVxx::graphics::surface_t &state) {
    const surface_key key{state.color_offset, state.zeta_offset, 0, 0,
                          state.pitch, state.zeta_pitch, NVxx::target_format(state.format), 0};
    u32 width = NVxx::surface_width(state), height = NVxx::surface_height(state);
    if (last_surface && key == last_surface_key && width == last_surface_width && height == last_surface_height)
        return last_surface;
    const u32 asked_width = width, asked_height = height;
    if (auto extent = surface_extents.find(key); extent != surface_extents.end()) {
        width = std::max(width, extent->second.first);
        height = std::max(height, extent->second.second);
    }
    if (auto found = surfaces.find(key); found != surfaces.end()) {
        if (found->second.width >= width && found->second.height >= height) {
            last_surface_key = key;
            last_surface_width = asked_width;
            last_surface_height = asked_height;
            return last_surface = &found->second;
        }
        last_surface = nullptr;
        if (display_surface == &found->second) { display_surface = nullptr; display_view = VK_NULL_HANDLE; }
        width = std::max(width, found->second.width);
        height = std::max(height, found->second.height);
        defer_destroy([this, old = found->second]() mutable { destroy_surface(old); });
        surfaces.erase(found);
    }
    gpu_surface surface{};
    surface.color_offset = state.color_offset;
    surface.zeta_offset = state.zeta_offset;
    surface.width = width;
    surface.height = height;
    surface.pitch = state.pitch;
    surface.type = state.type;
    surface.format = state.format & ~0xf000u;
    // One the frame before found tiny (end_usage_frame) is made at the console's size.
    if (const auto verdict = tiny_verdicts.find(usage_key{state.color_offset, width, height, NVxx::target_format(surface.format)});
        verdict != tiny_verdicts.end())
        surface.tiny = verdict->second;
    if (!make_color_image(surface, width, height, surface_sixths(surface))) return nullptr;
    surface.depth = get_depth(state, width, height);
    if (!surface.depth) {
        destroy_surface(surface);
        return nullptr;
    }
    // Define the first contents instead of exposing recycled Metal heap data.
    VkCommandBuffer initialize = begin_command();
    image_barrier(initialize, surface.color, VK_IMAGE_ASPECT_COLOR_BIT,
                  surface.color_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const VkClearColorValue black{};
    const VkImageSubresourceRange color_range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS};
    vkCmdClearColorImage(initialize, surface.color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         &black, 1, &color_range);
    submit_and_wait(initialize);
    last_surface = nullptr;
    auto [it, inserted] = surfaces.emplace(key, surface);
    if (inserted) {
        untiny_at(state.color_offset, &it->second);
        if (it->second.tiny && shares_memory(it->second)) untiny_at(state.color_offset);
    }
    find_zeta_pairs();
    note_alias_sizes(state.color_offset);
    note_row_aliases();
    return inserted ? &it->second : nullptr;
}

NVxx_renderer::depth_target *NVxx_renderer::get_depth(const NVxx::graphics::surface_t &state, u32 width,
                                                      u32 height) {
    depth_target &depth = depth_targets[depth_key{state.zeta_offset, state.zeta_pitch, state.format & 0xf0u}];
    if (depth.image && depth.width >= width && depth.height >= height) return &depth;
    width = std::max(width, depth.width);
    height = std::max(height, depth.height);
    if (depth.image) defer_destroy([this, old = depth]() mutable { destroy_depth(old); });
    depth = {};
    depth.zeta_offset = state.zeta_offset;
    depth.zeta_pitch = state.zeta_pitch;
    depth.z24 = ((state.format >> 4) & 3) == 2;
    depth.floating = state.format & NVxx::graphics::float_zeta;
    depth.width = width;
    depth.height = height;
    if (state.zeta_offset) untiny_at(state.zeta_offset);
    return make_depth_image(depth) ? &depth : nullptr;
}

VmaPool NVxx_renderer::target_pool(const VkImageCreateInfo &image) {
    if (!pool_targets) return VK_NULL_HANDLE;
    VmaAllocationCreateInfo want{};
    want.usage = VMA_MEMORY_USAGE_AUTO;
    u32 type = 0;
    if (vmaFindMemoryTypeIndexForImageInfo(allocator, &image, &want, &type) != VK_SUCCESS) return VK_NULL_HANDLE;
    if (const auto it = target_pools.find(type); it != target_pools.end()) return it->second;
    VmaPoolCreateInfo info{};
    info.memoryTypeIndex = type;
    info.blockSize = 64ull << 20;
    info.minBlockCount = 1;
    VmaPool pool{};
    if (vmaCreatePool(allocator, &info, &pool) != VK_SUCCESS) pool = VK_NULL_HANDLE;
    target_pools[type] = pool;
    return pool;
}

void NVxx_renderer::set_pool_targets(bool on) {
    if (on == pool_targets) return;
    pool_targets = on;
    if (on) return;
    // The held blocks go as their images do.
    for (auto &[type, pool] : target_pools)
        if (pool) vmaSetPoolMinBlockCount(allocator, pool, 0);
}

u64 NVxx_renderer::hold_target_pools() {
    u64 bytes = 0;
    if (!pool_targets) return 0;
    for (auto &[type, pool] : target_pools) {
        if (!pool) continue;
        VmaStatistics stats{};
        vmaGetPoolStatistics(allocator, pool, &stats);
        vmaSetPoolMinBlockCount(allocator, pool, stats.blockCount);
        bytes += stats.blockBytes;
    }
    return bytes;
}

VkResult NVxx_renderer::create_target_image(const VkImageCreateInfo &image, const VmaAllocationCreateInfo &allocation,
                                            VkImage &made, VmaAllocation &memory) {
    if (VmaPool pool = target_pool(image)) {
        VmaAllocationCreateInfo pooled = allocation;
        pooled.pool = pool;
        if (vmaCreateImage(allocator, &image, &pooled, &made, &memory, nullptr) == VK_SUCCESS) return VK_SUCCESS;
    }
    return vmaCreateImage(allocator, &image, &allocation, &made, &memory, nullptr);
}

bool NVxx_renderer::make_depth_image(depth_target &depth, VkCommandBuffer into) {
    depth.sixths = render_sixths;
    VmaAllocationCreateInfo allocation{};
    allocation.usage = VMA_MEMORY_USAGE_AUTO;
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.extent = {scaled(depth.width, depth.sixths), scaled(depth.height, depth.sixths), 1};
    if (!fits_device(image.extent)) return false;
    image.mipLevels = 1;
    image.arrayLayers = eye_layers();
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image.format = VK_FORMAT_D32_SFLOAT_S8_UINT;
    image.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                  VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                  VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VmaAllocation made{};
    if (create_target_image(image, allocation, depth.image, made) != VK_SUCCESS) {
        depth.image = VK_NULL_HANDLE;
        return false;
    }
    depth.allocation = made;
    depth.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    depth.view = make_view(depth.image, image.format, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                           VK_IMAGE_VIEW_TYPE_2D);
    depth.sample_view = make_view(depth.image, image.format, VK_IMAGE_ASPECT_DEPTH_BIT,
                                  VK_IMAGE_VIEW_TYPE_2D_ARRAY, eye_layers());
    depth.stencil_view = make_view(depth.image, image.format, VK_IMAGE_ASPECT_STENCIL_BIT,
                                   VK_IMAGE_VIEW_TYPE_2D_ARRAY, eye_layers());
    if (stereo)
        depth.eyes_view = make_view(depth.image, image.format, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                                    VK_IMAGE_VIEW_TYPE_2D_ARRAY, 2);
    VkCommandBuffer initialize = into ? into : begin_command();
    image_barrier(initialize, depth.image, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, depth.layout,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const VkClearDepthStencilValue far_depth{1.f, 0};
    const VkImageSubresourceRange depth_range{
        VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS};
    vkCmdClearDepthStencilImage(initialize, depth.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                &far_depth, 1, &depth_range);
    if (!into) submit_and_wait(initialize);
    return true;
}

void NVxx_renderer::destroy_depth(depth_target &depth) {
    if (depth.view) vkDestroyImageView(ctx->device, depth.view, nullptr);
    if (depth.sample_view) vkDestroyImageView(ctx->device, depth.sample_view, nullptr);
    if (depth.stencil_view) vkDestroyImageView(ctx->device, depth.stencil_view, nullptr);
    if (depth.eyes_view) vkDestroyImageView(ctx->device, depth.eyes_view, nullptr);
    if (depth.colour_view) vkDestroyImageView(ctx->device, depth.colour_view, nullptr);
    for (VkImageView view : depth.colour_sample_views)
        if (view) vkDestroyImageView(ctx->device, view, nullptr);
    if (depth.colour) vmaDestroyImage(allocator, depth.colour, static_cast<VmaAllocation>(depth.colour_allocation));
    if (depth.y16_view) vkDestroyImageView(ctx->device, depth.y16_view, nullptr);
    if (depth.y16_sample_view) vkDestroyImageView(ctx->device, depth.y16_sample_view, nullptr);
    if (depth.y16) vmaDestroyImage(allocator, depth.y16, static_cast<VmaAllocation>(depth.y16_allocation));
    if (depth.corner_view) vkDestroyImageView(ctx->device, depth.corner_view, nullptr);
    if (depth.corner) vmaDestroyImage(allocator, depth.corner, static_cast<VmaAllocation>(depth.corner_allocation));
    if (depth.image) vmaDestroyImage(allocator, depth.image, static_cast<VmaAllocation>(depth.allocation));
    depth = {};
}

// A linear depth texture smaller than the zeta image at its address reads only its own rows and columns: past them
// its addressing gives the border, not the image's further depths (Group S Challenge reads its shadow strip as a
// 2048x128 texture in a zeta image once drawn 2048x256, whose further rows held earlier depths). This copies the
// texture's corner of the image into an image of the texture's size, whose edges are the texture's.
bool NVxx_renderer::depth_corner(VkCommandBuffer command, depth_target &depth, u32 width, u32 height) {
    if (depth.corner && (depth.corner_width != width || depth.corner_height != height)) {
        defer_destroy([this, image = depth.corner, view = depth.corner_view, allocation = depth.corner_allocation]() {
            vkDestroyImageView(ctx->device, view, nullptr);
            vmaDestroyImage(allocator, image, static_cast<VmaAllocation>(allocation));
        });
        depth.corner = VK_NULL_HANDLE;
        depth.corner_view = VK_NULL_HANDLE;
        depth.corner_allocation = nullptr;
    }
    const VkImageAspectFlags both = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    if (!depth.corner) {
        VmaAllocationCreateInfo allocation{};
        allocation.usage = VMA_MEMORY_USAGE_AUTO;
        VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        image.imageType = VK_IMAGE_TYPE_2D;
        image.extent = {scaled(width, depth.sixths), scaled(height, depth.sixths), 1};
        image.mipLevels = 1;
        image.arrayLayers = eye_layers();
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        image.format = VK_FORMAT_D32_SFLOAT_S8_UINT;
        image.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VmaAllocation made{};
        if (vmaCreateImage(allocator, &image, &allocation, &depth.corner, &made, nullptr) != VK_SUCCESS) {
            depth.corner = VK_NULL_HANDLE;
            return false;
        }
        depth.corner_allocation = made;
        depth.corner_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        depth.corner_view = make_view(depth.corner, image.format, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_VIEW_TYPE_2D_ARRAY,
                                      eye_layers());
        depth.corner_width = width;
        depth.corner_height = height;
        depth.corner_written = ~u64{0};
    }
    if (depth.corner_written == depth.written) return true;
    image_barrier(command, depth.image, both, depth.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    image_barrier(command, depth.corner, both, depth.corner_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy region{};
    region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, eye_layers()};
    region.extent = {scaled(width, depth.sixths), scaled(height, depth.sixths), 1};
    vkCmdCopyImage(command, depth.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, depth.corner,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    image_barrier(command, depth.corner, both, depth.corner_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    depth.corner_written = depth.written;
    return true;
}

bool NVxx_renderer::make_color_image(gpu_surface &surface, u32 width, u32 height, u32 sixths) {
    VmaAllocationCreateInfo allocation{};
    allocation.usage = VMA_MEMORY_USAGE_AUTO;
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.extent = {scaled(width, sixths), scaled(height, sixths), 1};
    if (!fits_device(image.extent)) return false;
    image.mipLevels = 1;
    image.arrayLayers = eye_layers();
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image.format = VK_FORMAT_R8G8B8A8_UNORM;
    image.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (shader_blends()) image.usage |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
    VmaAllocation ca{};
    if (create_target_image(image, allocation, surface.color, ca) != VK_SUCCESS) return false;
    surface.color_allocation = ca;
    surface.color_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    surface.width = width;
    surface.height = height;
    surface.sixths = sixths;
    surface.color_view = make_view(surface.color, image.format, VK_IMAGE_ASPECT_COLOR_BIT);
    surface.color_sample_view = make_view(surface.color, image.format, VK_IMAGE_ASPECT_COLOR_BIT,
                                          VK_IMAGE_VIEW_TYPE_2D_ARRAY, eye_layers());
    if (stereo) {
        surface.color_eyes_view = make_view(surface.color, image.format, VK_IMAGE_ASPECT_COLOR_BIT,
                                            VK_IMAGE_VIEW_TYPE_2D_ARRAY, 2);
        surface.color_right_view = make_view(surface.color, image.format, VK_IMAGE_ASPECT_COLOR_BIT,
                                             VK_IMAGE_VIEW_TYPE_2D, 1, 1, 1);
    }
    return true;
}

NVxx_renderer::gpu_surface *NVxx_renderer::find_color_surface(
    u32 address, u32 width, u32 height) {
    gpu_surface *exact = nullptr;
    gpu_surface *best = nullptr;
    for (auto &[key, surface] : surfaces) {
        if (address == surface.color_offset) {
            if ((!width || surface.width == width) &&
                (!height || surface.height == height))
                return &surface;
            if (!exact || static_cast<u64>(surface.width) * surface.height >
                          static_cast<u64>(exact->width) * exact->height)
                exact = &surface;
            continue;
        }
        const u64 bytes = static_cast<u64>(surface.pitch ? surface.pitch : surface.width * 4) * surface.height;
        if (address >= surface.color_offset && static_cast<u64>(address) < static_cast<u64>(surface.color_offset) + bytes &&
            (!best || surface.color_offset > best->color_offset))
            best = &surface;
    }
    return exact ? exact : best;
}

// Targets at one address, pitch and format are one set of pixels. Ones of other sizes share the pixels
// they both cover (see layout_aliases).
NVxx_renderer::gpu_surface *NVxx_renderer::latest_alias(gpu_surface *surface) {
    gpu_surface *latest = surface;
    for (auto &[key, other] : surfaces)
        if (other.color_offset == surface->color_offset && other.pitch == surface->pitch &&
            NVxx::target_format(other.format) == NVxx::target_format(surface->format) &&
            other.sixths == surface->sixths &&
            ((other.width == surface->width && other.height == surface->height) || layout_aliases(other, *surface)) &&
            other.color && other.drawn > latest->drawn)
            latest = &other;
    return latest;
}

// Targets of other sizes that lay their pixels out alike share the top-left corner both cover: linear ones
// in rows at one pitch (Driver: Parallel Lines draws its scene 640x672 with its zeta buffer and adds its
// glow 640x588 with none), swizzled ones over the same 2^u by 2^v texels, which the format holds (X-Men: The
// Official Game blurs its 256x256 shadow mask into the target's first 128x128 pixels, a clip with no zeta
// buffer, and composites the whole 256x256 memory).
bool NVxx_renderer::layout_aliases(const gpu_surface &a, const gpu_surface &b) {
    return a.color_offset == b.color_offset && a.pitch == b.pitch && a.type == b.type && (a.type == 1 || a.type == 2) &&
           a.sixths == b.sixths && NVxx::target_format(a.format) == NVxx::target_format(b.format);
}

void NVxx_renderer::note_alias_sizes(u32 offset) {
    for (auto &[key, surface] : surfaces) {
        if (surface.color_offset != offset) continue;
        surface.smaller_alias = surface.format_alias = false;
        for (const auto &[other_key, other] : surfaces) {
            if (&other != &surface && layout_aliases(surface, other) &&
                (other.width > surface.width || other.height > surface.height))
                surface.smaller_alias = true;
            if (&other != &surface && other.color_offset == offset && other.pitch == surface.pitch &&
                other.type == 1 && surface.type == 1 &&
                other.sixths == surface.sixths &&
                NVxx::target_format(other.format) != NVxx::target_format(surface.format))
                surface.format_alias = true;
        }
    }
}

// A smaller target's pass hands its pixels to the larger ones at its address, which hold the rows and columns
// beyond it: Driver: Parallel Lines composites its 640x588 glow target's memory as a 640x960 texture, the rows below
// the glow its scene target's.
void NVxx_renderer::give_larger_aliases(VkCommandBuffer command, gpu_surface &drawn) {
    for (auto &[key, other] : surfaces)
        if (&other != &drawn && layout_aliases(drawn, other) && other.color &&
            (other.width > drawn.width || other.height > drawn.height))
            take_alias_colour(command, &other);
}

// The larger linear target whose rows this one lies in (NVxx::rows_within; issue 107): the one drawn last, and where.
NVxx_renderer::gpu_surface *NVxx_renderer::row_holder(const gpu_surface &inner, u32 &x, u32 &y) {
    gpu_surface *found = nullptr;
    if (inner.type != 1) return nullptr;
    const auto rows = [](const gpu_surface &s) { return NVxx::target_rows{s.color_offset, s.pitch, s.format, s.width, s.height}; };
    for (auto &[key, outer] : surfaces) {
        if (&outer == &inner || !outer.color || outer.type != 1 || outer.sixths != inner.sixths ||
            (found && outer.drawn <= found->drawn) || !NVxx::rows_within(rows(inner), rows(outer), x, y))
            continue;
        found = &outer;
    }
    return found;
}

void NVxx_renderer::note_row_aliases() {
    for (auto &[key, surface] : surfaces) {
        u32 x = 0, y = 0;
        surface.row_inner = row_holder(surface, x, y) != nullptr;
    }
}

void NVxx_renderer::copy_rows(VkCommandBuffer command, gpu_surface &from, u32 from_x, u32 from_y, gpu_surface &to,
                              u32 to_x, u32 to_y, u32 width, u32 height) {
    const u32 sixths = to.sixths;
    const u32 w = std::min(scaled(from_x + width, sixths) - scaled(from_x, sixths), scaled(to_x + width, sixths) - scaled(to_x, sixths));
    const u32 h = std::min(scaled(from_y + height, sixths) - scaled(from_y, sixths), scaled(to_y + height, sixths) - scaled(to_y, sixths));
    if (!w || !h) return;
    const VkImageLayout was = from.color_layout;
    image_barrier(command, from.color, VK_IMAGE_ASPECT_COLOR_BIT, from.color_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    image_barrier(command, to.color, VK_IMAGE_ASPECT_COLOR_BIT, to.color_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy region{};
    region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, eye_layers()};
    region.srcOffset = {static_cast<i32>(scaled(from_x, sixths)), static_cast<i32>(scaled(from_y, sixths)), 0};
    region.dstOffset = {static_cast<i32>(scaled(to_x, sixths)), static_cast<i32>(scaled(to_y, sixths)), 0};
    region.extent = {w, h, 1};
    vkCmdCopyImage(command, from.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to.color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   1, &region);
    // The draw this pass begins with may read it as a texture.
    if (was == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
        image_barrier(command, from.color, VK_IMAGE_ASPECT_COLOR_BIT, from.color_layout, was);
}

// The holder drew those rows since: the inner target begins with them.
void NVxx_renderer::take_row_holder(VkCommandBuffer command, gpu_surface &inner) {
    u32 x = 0, y = 0;
    gpu_surface *holder = row_holder(inner, x, y);
    if (!holder || holder->drawn <= inner.drawn) return;
    copy_rows(command, *holder, x, y, inner, 0, 0, inner.width, inner.height);
    inner.drawn = holder->drawn;
    ++inner.other_writes;
}

// What the inner target drew is the holder's rows too, which it scans out or reads whole.
void NVxx_renderer::give_row_holder(VkCommandBuffer command, gpu_surface &inner) {
    u32 x = 0, y = 0;
    gpu_surface *holder = row_holder(inner, x, y);
    if (!holder) return;
    copy_rows(command, inner, 0, 0, *holder, x, y, inner.width, inner.height);
    holder->drawn = inner.drawn;
    ++holder->other_writes;
    holder->channels |= inner.channels;
}

// Splinter Cell draws its scene with its zeta buffer bound and composites its bloom
// over it with none.
void NVxx_renderer::take_alias_colour(VkCommandBuffer command, gpu_surface *target) {
    if (target->is_twin) return; // a console-size copy is drawn, never taken from its target
    gpu_surface *source = latest_alias(target);
    if (source == target) return;
    const VkImageLayout was = source->color_layout;
    image_barrier(command, source->color, VK_IMAGE_ASPECT_COLOR_BIT, source->color_layout,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    image_barrier(command, target->color, VK_IMAGE_ASPECT_COLOR_BIT, target->color_layout,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy region{};
    region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, eye_layers()};
    region.extent = {scaled(std::min(target->width, source->width), target->sixths),
                     scaled(std::min(target->height, source->height), target->sixths), 1};
    vkCmdCopyImage(command, source->color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target->color,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    target->drawn = source->drawn;
    ++target->other_writes;
    target->channels = source->channels;
    // The draw this pass begins with may read it as a texture.
    if (was == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
        image_barrier(command, source->color, VK_IMAGE_ASPECT_COLOR_BIT, source->color_layout, was);
}

void NVxx_renderer::copy_blit(VkCommandBuffer command, gpu_surface &target, const NVxx::graphics::blit_capture_t &blit) {
    const u32 bytes = surface_pixel_bytes(target.format);
    gpu_surface *source = nullptr;
    for (auto &[key, surface] : surfaces)
        if (surface.color_offset == blit.source_offset && surface.pitch == blit.source_pitch && surface.color &&
            surface.drawn && surface_pixel_bytes(surface.format) == bytes && (!source || surface.drawn > source->drawn))
            source = &surface;
    if (!source || source == &target || blit.source_x + blit.width > source->width ||
        blit.source_y + blit.height > source->height || blit.x + blit.width > target.width ||
        blit.y + blit.height > target.height) {
        report_unmodelled("NVxx renderer", "2D blit from a target the renderer no longer holds");
        return;
    }
    take_alias_colour(command, &target);
    const u32 sx0 = scaled(blit.source_x, source->sixths), sy0 = scaled(blit.source_y, source->sixths);
    const u32 sx1 = scaled(blit.source_x + blit.width, source->sixths), sy1 = scaled(blit.source_y + blit.height, source->sixths);
    const u32 dx0 = scaled(blit.x, target.sixths), dy0 = scaled(blit.y, target.sixths);
    const u32 dx1 = scaled(blit.x + blit.width, target.sixths), dy1 = scaled(blit.y + blit.height, target.sixths);
    if (blit.beta != 255 || blit.alpha != blit.source) {
        if (!draw_blit(command, *source, target, {{static_cast<i32>(sx0), static_cast<i32>(sy0)}, {sx1 - sx0, sy1 - sy0}},
                       {{static_cast<i32>(dx0), static_cast<i32>(dy0)}, {dx1 - dx0, dy1 - dy0}}, blit.beta, blit.alpha))
            return;
        target.drawn = ++draw_serial;
        ++target.other_writes;
        target.channels = gpu_surface::every_channel;
        return;
    }
    image_barrier(command, source->color, VK_IMAGE_ASPECT_COLOR_BIT, source->color_layout,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    image_barrier(command, target.color, VK_IMAGE_ASPECT_COLOR_BIT, target.color_layout,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const VkImageSubresourceLayers layers{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, eye_layers()};
    if (sx1 - sx0 == dx1 - dx0 && sy1 - sy0 == dy1 - dy0) {
        VkImageCopy region{};
        region.srcSubresource = region.dstSubresource = layers;
        region.srcOffset = {static_cast<i32>(sx0), static_cast<i32>(sy0), 0};
        region.dstOffset = {static_cast<i32>(dx0), static_cast<i32>(dy0), 0};
        region.extent = {dx1 - dx0, dy1 - dy0, 1};
        vkCmdCopyImage(command, source->color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target.color,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    } else {
        VkImageBlit region{};
        region.srcSubresource = region.dstSubresource = layers;
        region.srcOffsets[0] = {static_cast<i32>(sx0), static_cast<i32>(sy0), 0};
        region.srcOffsets[1] = {static_cast<i32>(sx1), static_cast<i32>(sy1), 1};
        region.dstOffsets[0] = {static_cast<i32>(dx0), static_cast<i32>(dy0), 0};
        region.dstOffsets[1] = {static_cast<i32>(dx1), static_cast<i32>(dy1), 1};
        vkCmdBlitImage(command, source->color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target.color,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_NEAREST);
    }
    target.drawn = ++draw_serial;
    ++target.other_writes;
    target.channels = gpu_surface::every_channel;
}

bool NVxx_renderer::draw_blit(VkCommandBuffer command, gpu_surface &source, gpu_surface &target, const VkRect2D &from,
                              const VkRect2D &to, u32 beta, u32 alpha) {
    if (!from.extent.width || !from.extent.height || !to.extent.width || !to.extent.height || !make_zeta_pipelines()) return false;
    const VkDescriptorSet set = make_zeta_descriptor(source.color_sample_view, VK_NULL_HANDLE);
    if (!set) return false;
    image_barrier(command, source.color, VK_IMAGE_ASPECT_COLOR_BIT, source.color_layout,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    image_barrier(command, target.color, VK_IMAGE_ASPECT_COLOR_BIT, target.color_layout,
                  VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo colour{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    colour.imageView = stereo ? target.color_eyes_view : target.color_view;
    colour.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkExtent2D whole{scaled(target.width, target.sixths), scaled(target.height, target.sixths)};
    const bool covers = beta == 255 && !to.offset.x && !to.offset.y && to.extent.width >= whole.width && to.extent.height >= whole.height;
    colour.loadOp = covers ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD;
    colour.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea.extent = whole;
    rendering.layerCount = 1;
    rendering.viewMask = stereo ? 3u : 0u;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &colour;
    ctx->CmdBeginRendering(command, &rendering);
    const VkViewport viewport{0, 0, static_cast<f32>(rendering.renderArea.extent.width),
                              static_cast<f32>(rendering.renderArea.extent.height), 0, 1};
    vkCmdSetViewport(command, 0, 1, &viewport);
    vkCmdSetScissor(command, 0, 1, &to);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, blit_pipeline);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, zeta_layout, zeta_set, 1, &set, 0, nullptr);
    const f32 part = static_cast<f32>(beta) / 255.f;
    const bool fixed = alpha != NVxx::graphics::blit_capture_t::source;
    const f32 constants[4]{part, part, part, fixed ? 1.f : part};
    vkCmdSetBlendConstants(command, constants);
    const f32 scale_x = static_cast<f32>(from.extent.width) / static_cast<f32>(to.extent.width);
    const f32 scale_y = static_cast<f32>(from.extent.height) / static_cast<f32>(to.extent.height);
    const f32 push[5]{scale_x, scale_y, static_cast<f32>(from.offset.x) - static_cast<f32>(to.offset.x) * scale_x,
                      static_cast<f32>(from.offset.y) - static_cast<f32>(to.offset.y) * scale_y,
                      fixed ? static_cast<f32>(alpha == NVxx::graphics::blit_capture_t::ones) : -1.f};
    vkCmdPushConstants(command, zeta_layout, zeta_stages, 0, sizeof push, push);
    vkCmdDraw(command, 3, 1, 0, 0);
    ctx->CmdEndRendering(command);
    return true;
}

// The target drawn last at an offset, the larger of two drawn together.
NVxx_renderer::gpu_surface *NVxx_renderer::latest_drawn(u32 offset) {
    gpu_surface *latest = nullptr;
    for (auto &[key, surface] : surfaces)
        if (surface.color_offset == offset && surface.drawn &&
            (!latest || surface.drawn > latest->drawn ||
             (surface.drawn == latest->drawn && static_cast<u64>(surface.width) * surface.height >
                                                    static_cast<u64>(latest->width) * latest->height)))
            latest = &surface;
    return latest;
}

// A cube map (SET_TEXTURE_FORMAT bit 2) holds six faces one after another in memory, each a target of its own when a
// game draws them: the target at the texture's offset is the first face only, so a cube map reads its faces' images
// together (current_cube) or memory. World Championship Snooker 2004's balls read the first face of the room six times
// (issue 83).
NVxx_renderer::gpu_surface *NVxx_renderer::sampled_surface(const NVxx::graphics::tex_stage_t &stage) {
    if (stage.format & (1u << 2)) return nullptr;
    gpu_surface *latest = latest_drawn(stage.offset);
    if (!latest || !NVxx::texture_reads_target((stage.format >> 8) & 0xff, latest->format)) return nullptr;
    if (twin_reads != twin_read::none && latest->twin && latest->twin_valid) [[unlikely]]
        if ((twin_reads == twin_read::mirror || twin_reader_area > static_cast<u64>(latest->width) * latest->height) &&
            twin_levels(stage, *latest))
            return latest->twin;
    return latest;
}

// Whether every target that is a mipmap level of this stage's texture has a current copy, as its base has: the levels are
// read all at the console's size or all at the render scale (Yager's water shrinks a height map through its levels).
bool NVxx_renderer::twin_levels(const NVxx::graphics::tex_stage_t &stage, const gpu_surface &base) {
    const NVxx::texture_layout layout = NVxx::layout_of(stage);
    if (layout.levels < 2 || layout.linear || layout.cube || layout.volume || base.width != layout.width || base.height != layout.height)
        return true;
    const u32 bytes = NVxx::texel_bytes((stage.format >> 8) & 0xff);
    for (u32 k = 1, offset = stage.offset; k < layout.levels; ++k) {
        offset += std::max(layout.width >> (k - 1), 1u) * std::max(layout.height >> (k - 1), 1u) * bytes;
        const gpu_surface *level = latest_drawn(offset);
        if (!level || !level->color || (level->format & 0xffff) != (base.format & 0xffff) || level->sixths != base.sixths ||
            level->width != std::max(layout.width >> k, 1u) || level->height != std::max(layout.height >> k, 1u))
            return true;
        if (!level->twin || !level->twin_valid) return false;
    }
    return true;
}

NVxx_renderer::gpu_surface *NVxx_renderer::ensure_twin(gpu_surface &surface) {
    if (surface.twin) return surface.twin;
    auto *twin = new gpu_surface{};
    twin->color_offset = surface.color_offset;
    twin->zeta_offset = surface.zeta_offset;
    twin->width = surface.width;
    twin->height = surface.height;
    twin->pitch = surface.pitch;
    twin->type = surface.type;
    twin->format = surface.format;
    twin->depth = surface.depth;
    twin->tiny = twin->is_twin = true; // reads_wide: a shrink drawn into it takes the source at the console's size
    if (!make_color_image(*twin, surface.width, surface.height, scale_one)) {
        delete twin;
        return nullptr;
    }
    surface.twin = twin;
    surface.twin_valid = false;
    return twin;
}

void NVxx_renderer::resync_twin(VkCommandBuffer command, gpu_surface &surface) {
    gpu_surface &twin = *surface.twin;
    image_barrier(command, surface.color, VK_IMAGE_ASPECT_COLOR_BIT, surface.color_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    image_barrier(command, twin.color, VK_IMAGE_ASPECT_COLOR_BIT, twin.color_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageBlit blit{};
    blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, eye_layers()};
    blit.srcOffsets[1] = {static_cast<i32>(scaled(surface.width, surface.sixths)), static_cast<i32>(scaled(surface.height, surface.sixths)), 1};
    blit.dstOffsets[1] = {static_cast<i32>(surface.width), static_cast<i32>(surface.height), 1};
    vkCmdBlitImage(command, surface.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, twin.color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                   &blit, VK_FILTER_LINEAR);
    twin.drawn = ++draw_serial;
    surface.twin_valid = true;
}

void NVxx_renderer::drop_twins() {
    for (auto &[key, surface] : surfaces)
        if (gpu_surface *twin = surface.twin) {
            surface.twin = nullptr;
            surface.twin_valid = false;
            defer_destroy([this, twin]() { destroy_surface(*twin); delete twin; });
        }
}

u32 NVxx_renderer::chain_levels(const NVxx::graphics::tex_stage_t &stage, u32 color,
                                std::array<gpu_surface *, 13> &levels) {
    const NVxx::texture_layout layout = NVxx::layout_of(stage);
    // Signed channels read a copy of the target (sample_copy_view), of its first level only.
    if (layout.levels < 2 || layout.linear || layout.cube || layout.volume || (stage.filter >> 28)) return 0;
    gpu_surface *base = sampled_surface(stage);
    if (!base || !base->color || base->width != layout.width || base->height != layout.height ||
        surface_sample_view(*base, color) != base->color_sample_view)
        return 0;
    const u32 bytes = NVxx::texel_bytes(color);
    levels[0] = base;
    u32 count = 1, offset = stage.offset;
    for (; count < layout.levels && count < levels.size(); ++count) {
        offset += std::max(layout.width >> (count - 1), 1u) * std::max(layout.height >> (count - 1), 1u) * bytes;
        // The format word's high half is a swizzled target's log2 size: the levels share the rest.
        gpu_surface *level = latest_drawn(offset);
        if (base->is_twin && level) [[unlikely]] level = level->twin_valid ? level->twin : nullptr;
        if (!level || !level->color || (level->format & 0xffff) != (base->format & 0xffff) || level->sixths != base->sixths ||
            level->width != std::max(layout.width >> count, 1u) || level->height != std::max(layout.height >> count, 1u))
            break;
        levels[count] = level;
    }
    return count > 1 ? count : 0;
}

// A texture's levels chained at the console's size (Draw both) are kept beside those at the render scale: an offset's low
// bits are zero.
u32 NVxx_renderer::mip_chain_key(const NVxx::graphics::tex_stage_t &stage) {
    if (twin_reads == twin_read::none) [[likely]] return stage.offset;
    const gpu_surface *base = sampled_surface(stage);
    return stage.offset | (base && base->is_twin ? 1u : 0u);
}

NVxx_renderer::mip_chain *NVxx_renderer::current_mip_chain(const NVxx::graphics::tex_stage_t &stage, u32 color) {
    const auto found = mip_chains.find(mip_chain_key(stage));
    if (found == mip_chains.end()) return nullptr;
    std::array<gpu_surface *, 13> levels{};
    const u32 count = chain_levels(stage, color, levels);
    mip_chain &chain = found->second;
    if (!count || chain.levels != count || chain.width != levels[0]->width || chain.height != levels[0]->height ||
        chain.sixths != levels[0]->sixths)
        return nullptr;
    for (u32 k = 0; k < count; ++k)
        if (chain.sources[k] != levels[k]->color || chain.drawn[k] != levels[k]->drawn) return nullptr;
    return &chain;
}

void NVxx_renderer::make_mip_chain(VkCommandBuffer command, const NVxx::graphics::tex_stage_t &stage, u32 color) {
    std::array<gpu_surface *, 13> levels{};
    const u32 count = chain_levels(stage, color, levels);
    if (!count) return;
    gpu_surface &base = *levels[0];
    const u32 key = mip_chain_key(stage);
    mip_chain &chain = mip_chains[key];
    const u32 image_w = scaled(base.width, base.sixths), image_h = scaled(base.height, base.sixths);
    if (chain.image && (chain.levels != count || chain.width != base.width || chain.height != base.height ||
                        chain.sixths != base.sixths)) {
        defer_destroy([this, image = chain.image, allocation = chain.allocation, view = chain.view] {
            vkDestroyImageView(ctx->device, view, nullptr);
            vmaDestroyImage(allocator, image, static_cast<VmaAllocation>(allocation));
        });
        chain = {};
    }
    if (!chain.image) {
        VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = VK_FORMAT_R8G8B8A8_UNORM;
        image.extent = {image_w, image_h, 1};
        image.mipLevels = count;
        image.arrayLayers = eye_layers();
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo allocation{};
        allocation.usage = VMA_MEMORY_USAGE_AUTO;
        VmaAllocation made{};
        if (vmaCreateImage(allocator, &image, &allocation, &chain.image, &made, nullptr) != VK_SUCCESS) {
            mip_chains.erase(key);
            return;
        }
        chain.allocation = made;
        chain.view = make_view(chain.image, image.format, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_VIEW_TYPE_2D_ARRAY,
                               eye_layers(), count);
        chain.levels = count;
        chain.width = base.width;
        chain.height = base.height;
        chain.sixths = base.sixths;
    }
    image_barrier(command, chain.image, VK_IMAGE_ASPECT_COLOR_BIT, chain.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    for (u32 k = 0; k < count; ++k) {
        gpu_surface &level = *levels[k];
        image_barrier(command, level.color, VK_IMAGE_ASPECT_COLOR_BIT, level.color_layout,
                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        // The level's own image and the chain's level can differ by a pixel at a fractional scale: a blit fits it.
        VkImageBlit region{};
        region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, eye_layers()};
        region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, k, 0, eye_layers()};
        region.srcOffsets[1] = {static_cast<i32>(scaled(level.width, level.sixths)),
                                static_cast<i32>(scaled(level.height, level.sixths)), 1};
        region.dstOffsets[1] = {static_cast<i32>(std::max(image_w >> k, 1u)), static_cast<i32>(std::max(image_h >> k, 1u)), 1};
        vkCmdBlitImage(command, level.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, chain.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_NEAREST);
        chain.sources[k] = level.color;
        chain.drawn[k] = level.drawn;
    }
    image_barrier(command, chain.image, VK_IMAGE_ASPECT_COLOR_BIT, chain.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

void NVxx_renderer::destroy_mip_chains() {
    for (auto &[offset, chain] : mip_chains) {
        if (chain.view) vkDestroyImageView(ctx->device, chain.view, nullptr);
        if (chain.image) vmaDestroyImage(allocator, chain.image, static_cast<VmaAllocation>(chain.allocation));
    }
    mip_chains.clear();
}

// Memory holds the pixels drawn there last in the rows that drawing laid them out in: a texture at
// that drawing's pitch reads them as drawn, one at another pitch reads the same bytes as other rows. So for a swizzled
// texture of a swizzled drawing's size: Ghost Recon 2: Summit Strike draws a 256x256 color table, reads it, and draws a
// 400x150 picture in rows there after; a batch that began between the first two read the second's rows as the table, and
// the first player's half of the screen came out pink and green.
void NVxx_renderer::mark_brought(const NVxx::render_batch &batch, gpu_surface &surface) {
    const u32 offset = surface.color_offset;
    gpu_surface *last = nullptr;
    for (auto &[key, other] : surfaces)
        if (other.color_offset == offset && other.drawn && (!last || other.drawn > last->drawn)) last = &other;
    surface.drawn = ++draw_serial;
    ++surface.other_writes;
    surface.channels = gpu_surface::every_channel;
    if (!last || last == &surface || (last->pitch == surface.pitch && last->type == surface.type)) return;
    for (const auto &[key, depth] : depth_targets)
        if (depth.image && depth.zeta_offset == offset && depth.written > last->drawn) return;
    for (size_t i = 0; i < batch.commands.size(); ++i) {
        const auto &command = batch.commands[i];
        if (std::holds_alternative<NVxx::graphics::report_capture_t>(command) || NVxx::alike_last(command)) continue;
        const u8 sampled = batch.sampled_targets.empty() ? 0xff : batch.sampled_targets[i];
        if (const auto *draw = std::get_if<NVxx::graphics::draw_capture_t>(&command))
            for (u32 stage = 0; stage < 4; ++stage) {
                const auto &read = draw->stages[stage];
                if (!((sampled >> stage) & 1) || !(read.control0 & (1u << 30)) || read.offset != offset) continue;
                const NVxx::texture_layout layout = NVxx::layout_of(read);
                if (!layout.linear) {
                    const u32 texels = (read.format >> 20 & 0xf) | (read.format >> 24 & 0xf) << 8; // log2 of width, height
                    const auto lies_so = [&](const gpu_surface &drawn) {
                        return drawn.type == 2 && drawn.format >> 16 == texels && NVxx::texture_reads_target(layout.color, drawn.format);
                    };
                    if (lies_so(surface)) return;
                    if (!lies_so(*last)) continue;
                    last->drawn = ++draw_serial;
                    ++last->other_writes;
                    return;
                }
                if (surface.type == 1 && layout.pitch == surface.pitch) return;
                if (last->type == 1 && layout.pitch == last->pitch && NVxx::texture_reads_target(layout.color, last->format)) {
                    last->drawn = ++draw_serial;
                    ++last->other_writes;
                    return;
                }
            }
        const auto &state = NVxx::command_surface(command);
        if ((state.color_offset == offset && NVxx::writes_colour(command)) || state.zeta_offset == offset) return;
    }
}

NVxx_renderer::depth_target *NVxx_renderer::find_depth_target(u32 address, u32 width, u32 height) {
    depth_target *exact = nullptr;
    depth_target *best = nullptr;
    for (auto &[key, depth] : depth_targets) {
        if (!depth.image) continue;
        if (address == depth.zeta_offset) {
            if ((!width || depth.width == width) && (!height || depth.height == height)) return &depth;
            if (!exact || static_cast<u64>(depth.width) * depth.height > static_cast<u64>(exact->width) * exact->height) exact = &depth;
            continue;
        }
        const u64 bytes = static_cast<u64>(depth.width) * depth.height * 4;
        if (address >= depth.zeta_offset && static_cast<u64>(address) < static_cast<u64>(depth.zeta_offset) + bytes &&
            (!best || depth.zeta_offset > best->zeta_offset))
            best = &depth;
    }
    return exact ? exact : best;
}

VkImageView NVxx_renderer::make_swizzled_view(VkImage image, VkFormat format, VkComponentMapping components,
                                              u32 layers) {
    VkImageViewCreateInfo create{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    create.image = image;
    create.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    create.format = format;
    create.components = components;
    create.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
    VkImageView view{};
    vkCreateImageView(ctx->device, &create, nullptr, &view);
    return view;
}

static VkComponentMapping byte_order_mapping(const u8 (&byte_of)[4], const VkComponentSwizzle (&image_channel)[4]) {
    const auto take = [&](u8 b) { return b < 4 ? image_channel[b] : VK_COMPONENT_SWIZZLE_ONE; };
    return {take(byte_of[0]), take(byte_of[1]), take(byte_of[2]), take(byte_of[3])};
}

static constexpr VkComponentSwizzle image_channels[4]{VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B,
                                                      VK_COMPONENT_SWIZZLE_A};

// Which of the views of a copy of a 32-bit, B8 or G8B8 target's image a texture format reads it through (0 the image
// as it is), and with a mapping, the channels that view takes. A 16-bit target's copy is read as it is.
static u32 copy_view_of(u32 surface_format, u32 color, VkComponentMapping *mapping = nullptr) {
    static constexpr VkComponentSwizzle argb_bytes[4]{VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_R,
                                                      VK_COMPONENT_SWIZZLE_A};
    u8 channel_of[4];
    switch (surface_format & 0xf) {
        case 4: case 5: case 6: case 7: case 8: {
            if (!NVxx::texel_byte_order(color, channel_of)) return 0;
            if (mapping) *mapping = byte_order_mapping(channel_of, argb_bytes);
            return NVxx::texel_order_index(channel_of);
        }
        case 9: case 10: {
            const u32 view = NVxx::narrow_target_view(color, surface_format, channel_of);
            if (view && mapping) *mapping = byte_order_mapping(channel_of, image_channels);
            return view;
        }
        default: return 0;
    }
}

VkImageView NVxx_renderer::zeta_colour_view(depth_target &depth, u32 color) {
    u8 byte_of[4];
    if (!depth.colour || !NVxx::texel_byte_order(color, byte_of)) return VK_NULL_HANDLE;
    VkImageView &view = depth.colour_sample_views[NVxx::texel_order_index(byte_of)];
    if (view) return view;
    static constexpr VkComponentSwizzle in_order[4]{VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B,
                                                    VK_COMPONENT_SWIZZLE_A};
    view = make_swizzled_view(depth.colour, VK_FORMAT_R8G8B8A8_UNORM, byte_order_mapping(byte_of, in_order),
                              eye_layers());
    return view;
}

// A 32-bit target's pixels are A8R8G8B8 words in memory: blue in byte 0, green, red, then alpha. The view of a target's
// image a texture format reads it through: 0 the image as it is, else the view's slot, with mapping its channels.
static u32 sample_mapping(u32 surface_format, u32 color, VkComponentMapping &mapping) {
    u8 byte_of[4];
    switch (surface_format & 0xf) {
        case 1: case 2: case 3: {
            // A 16-bit target stores no alpha, its image the draw's: R5G6B5 and X1R5G5B5 read 1, A1R5G5B5 the bit the
            // target writes in its place, 0 for X1R5G5B5_Z1R5G5B5 (1) and 1 for X1R5G5B5_O1R5G5B5 (2).
            const bool zero = (color == 0x02 || color == 0x10) && (surface_format & 0xf) == 1;
            mapping = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B,
                       zero ? VK_COMPONENT_SWIZZLE_ZERO : VK_COMPONENT_SWIZZLE_ONE};
            return zero ? 2 : 1;
        }
        case 9: case 10: {
            // A B8 or G8B8 target's bytes are its image's blue and green: Y8 over B8 reads (B, B, B, 1).
            const u32 slot = NVxx::narrow_target_view(color, surface_format, byte_of);
            if (slot) mapping = byte_order_mapping(byte_of, image_channels);
            return slot;
        }
        default: break;
    }
    if (NVxx::surface_bytes(surface_format) != 4 || !NVxx::texel_byte_order(color, byte_of)) return 0;
    const u32 order = NVxx::texel_order_index(byte_of);
    static constexpr VkComponentSwizzle argb_bytes[4]{VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_R,
                                                      VK_COMPONENT_SWIZZLE_A};
    if (order) mapping = byte_order_mapping(byte_of, argb_bytes);
    return order;
}

VkImageView NVxx_renderer::surface_sample_view(gpu_surface &surface, u32 color) {
    VkComponentMapping mapping{};
    const u32 slot = sample_mapping(surface.format, color, mapping);
    if (!slot) return surface.color_sample_view;
    VkImageView &view = surface.color_order_views[slot];
    if (!view) view = make_swizzled_view(surface.color, VK_FORMAT_R8G8B8A8_UNORM, mapping, eye_layers());
    return view;
}

// The six faces of a cube map read from targets (current_cube): each the target drawn last where the texture's layout
// puts that face, swizzled as a face is, of the face's size and in a format the texture reads. A cube map of more than
// one level reads memory.
bool NVxx_renderer::cube_faces(const NVxx::graphics::tex_stage_t &stage, u32 color, std::array<gpu_surface *, 6> &faces) {
    const NVxx::texture_layout layout = NVxx::layout_of(stage);
    if (!layout.cube || layout.levels != 1) return false;
    for (u32 k = 0; k < 6; ++k) {
        gpu_surface *face = latest_drawn(stage.offset + static_cast<u32>(k * layout.face_bytes));
        if (!face || !face->color || face->type != 2 || face->width != layout.width || face->height != layout.height ||
            !NVxx::texture_reads_target(color, face->format) ||
            (k && (face->sixths != faces[0]->sixths || (face->format & 0xf) != (faces[0]->format & 0xf))))
            return false;
        faces[k] = face;
    }
    return true;
}

NVxx_renderer::cube_image *NVxx_renderer::current_cube(const NVxx::graphics::tex_stage_t &stage, u32 color) {
    const auto found = cube_images.find(stage.offset);
    if (found == cube_images.end()) return nullptr;
    std::array<gpu_surface *, 6> faces{};
    if (!cube_faces(stage, color, faces)) return nullptr;
    cube_image &cube = found->second;
    if (cube.width != faces[0]->width || cube.height != faces[0]->height || cube.sixths != faces[0]->sixths ||
        cube.format != (faces[0]->format & 0xf))
        return nullptr;
    for (u32 k = 0; k < 6; ++k)
        if (cube.sources[k] != faces[k]->color || cube.drawn[k] != faces[k]->drawn) return nullptr;
    return &cube;
}

void NVxx_renderer::make_cube(VkCommandBuffer command, const NVxx::graphics::tex_stage_t &stage, u32 color) {
    std::array<gpu_surface *, 6> faces{};
    if (!cube_faces(stage, color, faces)) return;
    const gpu_surface &first = *faces[0];
    cube_image &cube = cube_images[stage.offset];
    const u32 image_w = scaled(first.width, first.sixths), image_h = scaled(first.height, first.sixths);
    if (cube.image && (cube.width != first.width || cube.height != first.height || cube.sixths != first.sixths ||
                       cube.format != (first.format & 0xf))) {
        defer_destroy([this, image = cube.image, allocation = cube.allocation, views = cube.views] {
            for (VkImageView view : views)
                if (view) vkDestroyImageView(ctx->device, view, nullptr);
            vmaDestroyImage(allocator, image, static_cast<VmaAllocation>(allocation));
        });
        cube = {};
    }
    if (!cube.image) {
        VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = VK_FORMAT_R8G8B8A8_UNORM;
        image.extent = {image_w, image_h, 1};
        image.mipLevels = 1;
        image.arrayLayers = 6;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo allocation{};
        allocation.usage = VMA_MEMORY_USAGE_AUTO;
        VmaAllocation made{};
        if (vmaCreateImage(allocator, &image, &allocation, &cube.image, &made, nullptr) != VK_SUCCESS) {
            cube_images.erase(stage.offset);
            return;
        }
        cube.allocation = made;
        cube.width = first.width;
        cube.height = first.height;
        cube.sixths = first.sixths;
        cube.format = first.format & 0xf;
    }
    image_barrier(command, cube.image, VK_IMAGE_ASPECT_COLOR_BIT, cube.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    for (u32 k = 0; k < 6; ++k) {
        gpu_surface &face = *faces[k];
        const VkImageLayout was = face.color_layout;
        image_barrier(command, face.color, VK_IMAGE_ASPECT_COLOR_BIT, face.color_layout,
                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        // A stereo target's first eye: the faces of a reflection are the same for both.
        VkImageCopy copy{};
        copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, k, 1};
        copy.extent = {image_w, image_h, 1};
        vkCmdCopyImage(command, face.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, cube.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        // Another stage of the same draw may read the face as a 2D texture.
        if (was == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
            image_barrier(command, face.color, VK_IMAGE_ASPECT_COLOR_BIT, face.color_layout, was);
        cube.sources[k] = face.color;
        cube.drawn[k] = face.drawn;
    }
    image_barrier(command, cube.image, VK_IMAGE_ASPECT_COLOR_BIT, cube.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

// The cube image read through the channels surface_sample_view reads its faces through.
VkImageView NVxx_renderer::cube_view(cube_image &cube, u32 color) {
    VkComponentMapping mapping{};
    const u32 slot = sample_mapping(cube.format, color, mapping);
    VkImageView &view = cube.views[slot];
    if (!view) view = make_swizzled_view(cube.image, VK_FORMAT_R8G8B8A8_UNORM, mapping, 6);
    return view;
}

void NVxx_renderer::destroy_cube_images() {
    for (auto &[offset, cube] : cube_images) {
        for (VkImageView view : cube.views)
            if (view) vkDestroyImageView(ctx->device, view, nullptr);
        if (cube.image) vmaDestroyImage(allocator, cube.image, static_cast<VmaAllocation>(cube.allocation));
    }
    cube_images.clear();
}

// A stage reading channels as signed, read by BUMPENVMAP, takes the bytes as two's complement;
// the target's own image cannot be viewed through an R8G8B8A8_SNORM view without being made
// MUTABLE_FORMAT, which may cost every target its compression. A draw reading the target it
// draws into reads its contents before the draw, as the card's texture unit reads memory.
VkImageView NVxx_renderer::sample_copy_view(VkCommandBuffer command, gpu_surface &surface, u32 color,
                                            bool signed_channels, size_t through) {
    // A 32-bit target's bytes, and a B8 or G8B8 target's, are its image's channels: read as signed they are memory's.
    if (!surface.color ||
        (signed_channels && NVxx::surface_bytes(surface.format) != 4 && !NVxx::narrow_target(surface.format)))
        return VK_NULL_HANDLE;
    const u32 order = copy_view_of(surface.format, color);
    if (!surface.copy) {
        VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        image.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = VK_FORMAT_R8G8B8A8_UNORM;
        image.extent = {scaled(surface.width, surface.sixths), scaled(surface.height, surface.sixths), 1};
        image.mipLevels = image.arrayLayers = 1;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                      (copy_box_pipeline ? VK_IMAGE_USAGE_STORAGE_BIT : 0u);
        VmaAllocationCreateInfo allocation{};
        allocation.usage = VMA_MEMORY_USAGE_AUTO;
        VmaAllocation made{};
        if (vmaCreateImage(allocator, &image, &allocation, &surface.copy, &made, nullptr) != VK_SUCCESS) {
            surface.copy = VK_NULL_HANDLE;
            return VK_NULL_HANDLE;
        }
        surface.copy_allocation = made;
        surface.copy_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        surface.copy_drawn = ~u64{0};
        surface.copy_width = image.extent.width;
        surface.copy_height = image.extent.height;
    }
    if (surface.copy_drawn != surface.drawn) {
        if (!copy_by_box(command, surface, through)) {
            image_barrier(command, surface.color, VK_IMAGE_ASPECT_COLOR_BIT, surface.color_layout,
                          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            image_barrier(command, surface.copy, VK_IMAGE_ASPECT_COLOR_BIT, surface.copy_layout,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkImageCopy region{};
            region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.extent = {scaled(surface.width, surface.sixths), scaled(surface.height, surface.sixths), 1};
            vkCmdCopyImage(command, surface.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, surface.copy,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            image_barrier(command, surface.copy, VK_IMAGE_ASPECT_COLOR_BIT, surface.copy_layout,
                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        surface.copy_drawn = surface.drawn;
        auto &box = surface.box;
        box.open = copy_box_pipeline && !stereo;
        box.batch = render_generation;
        box.other = surface.other_writes;
        box.first = through;
    }
    VkImageView &view = (signed_channels ? surface.copy_signed_views : surface.copy_views)[order];
    if (view) return view;
    VkComponentMapping mapping{};
    copy_view_of(surface.format, color, &mapping);
    view = make_swizzled_view(surface.copy, signed_channels ? VK_FORMAT_R8G8B8A8_SNORM : VK_FORMAT_R8G8B8A8_UNORM,
                              order ? mapping : VkComponentMapping{});
    return view;
}

bool NVxx_renderer::make_box_set(gpu_surface &surface) {
    if (surface.box_set && surface.box_view == surface.color_view) return true;
    if (surface.box_set) {
        defer_destroy([this, old = surface.box_set]() mutable { vkFreeDescriptorSets(ctx->device, copy_box_pool, 1, &old); });
        surface.box_set = VK_NULL_HANDLE;
    }
    if (!copy_box_pool || !surface.color_view || !surface.copy) return false;
    if (!surface.copy_store_view)
        surface.copy_store_view = make_view(surface.copy, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT);
    if (copy_box_check && !surface.check) {
        VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = VK_FORMAT_R8G8B8A8_UNORM;
        image.extent = {surface.copy_width, surface.copy_height, 1};
        image.mipLevels = image.arrayLayers = 1;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo allocation{};
        allocation.usage = VMA_MEMORY_USAGE_AUTO;
        VmaAllocation made{};
        if (vmaCreateImage(allocator, &image, &allocation, &surface.check, &made, nullptr) != VK_SUCCESS) {
            surface.check = VK_NULL_HANDLE;
            return false;
        }
        surface.check_allocation = made;
        surface.check_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        surface.check_view = make_view(surface.check, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT);
    }
    if (!surface.copy_store_view || (copy_box_check && !surface.check_view)) return false;
    VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    info.descriptorPool = copy_box_pool;
    info.descriptorSetCount = 1;
    info.pSetLayouts = &copy_box_set_layout;
    if (vkAllocateDescriptorSets(ctx->device, &info, &surface.box_set) != VK_SUCCESS) {
        surface.box_set = VK_NULL_HANDLE;
        return false;
    }
    const VkDescriptorBufferInfo boxes{copy_boxes.buffer, 0, VK_WHOLE_SIZE};
    const VkDescriptorImageInfo target{VK_NULL_HANDLE, surface.color_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo copy{VK_NULL_HANDLE, surface.copy_store_view, VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorImageInfo check{VK_NULL_HANDLE, copy_box_check ? surface.check_view : surface.copy_store_view,
                                      VK_IMAGE_LAYOUT_GENERAL};
    std::array<VkWriteDescriptorSet, 4> writes{};
    for (u32 i = 0; i < writes.size(); ++i) {
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[i].dstSet = surface.box_set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
    }
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[0].pBufferInfo = &boxes;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    writes[1].pImageInfo = &target;
    writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[2].pImageInfo = &copy;
    writes[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[3].pImageInfo = &check;
    vkUpdateDescriptorSets(ctx->device, static_cast<u32>(writes.size()), writes.data(), 0, nullptr);
    surface.box_view = surface.color_view;
    return true;
}

bool NVxx_renderer::copy_by_box(VkCommandBuffer command, gpu_surface &surface, size_t through) {
    auto &box = surface.box;
    const u32 width = scaled(surface.width, surface.sixths), height = scaled(surface.height, surface.sixths);
    u32 reason = !copy_box_pipeline || stereo || !batch_vertex_set || !bounds_command ? 4u
                 : !box.open ? 0u
                 : surface.other_writes != box.other ? 2u
                 : box.batch != render_generation || box.first > through || through > prepared_draws.size() ? 3u
                 : surface.copy_width != width || surface.copy_height != height ? 4u
                 : 5u;
    if (reason == 5u) {
        box_ranges.clear();
        for (size_t d = box.first; d < through; ++d) {
            const prepared_draw &draw = prepared_draws[d];
            const NVxx::graphics::draw_capture_t &drawn = *draw.command;
            if (!drawn.rs.color_mask) continue;
            const auto &state = drawn.surface_state;
            const surface_key key{state.color_offset, state.zeta_offset, 0, 0,
                                  state.pitch, state.zeta_pitch, NVxx::target_format(state.format), 0};
            if (const auto found = surfaces.find(key); found == surfaces.end() || &found->second != &surface) continue;
            // Lines and points reach past their vertices by their width and size, and a face drawn as its edges or
            // corners by those.
            if (draw.assembly != topology::triangles || drawn.rs.front_polygon_mode != 0x1b02 ||
                drawn.rs.back_polygon_mode != 0x1b02 || box_ranges.size() >= 48) {
                reason = 1u;
                break;
            }
            const std::pair<u32, u32> range{draw.vertex_base, drawn.records + draw.back_records};
            if (box_ranges.empty() || box_ranges.back() != range) box_ranges.push_back(range);
        }
    }
    if (reason != 5u || !make_box_set(surface)) {
        ++whole_copies[std::min(reason, 4u)];
        return false;
    }
    const u32 slot = copy_box_next++ % copy_box_slots;
    {
        i32 *const words = static_cast<i32 *>(copy_boxes.map) + static_cast<size_t>(slot) * 8;
        std::fill(words, words + 8, std::numeric_limits<i32>::min());
        vmaFlushAllocation(allocator, static_cast<VmaAllocation>(copy_boxes.allocation),
                           static_cast<VkDeviceSize>(slot) * 8 * sizeof(u32), 8 * sizeof(u32));
    }
    if (copy_box_check) {
        image_barrier(command, surface.color, VK_IMAGE_ASPECT_COLOR_BIT, surface.color_layout,
                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        image_barrier(command, surface.check, VK_IMAGE_ASPECT_COLOR_BIT, surface.check_layout,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageCopy region{};
        region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.extent = {width, height, 1};
        vkCmdCopyImage(command, surface.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, surface.check,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        image_barrier(command, surface.check, VK_IMAGE_ASPECT_COLOR_BIT, surface.check_layout, VK_IMAGE_LAYOUT_GENERAL);
    }
    {
        std::array<VkImageMemoryBarrier, 2> images{};
        u32 count = 0;
        for (auto [image, layout, wanted, dst] : {std::tuple{surface.color, &surface.color_layout,
                                                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VkAccessFlags{VK_ACCESS_SHADER_READ_BIT}},
                                                  std::tuple{surface.copy, &surface.copy_layout, VK_IMAGE_LAYOUT_GENERAL,
                                                             VkAccessFlags{VK_ACCESS_SHADER_WRITE_BIT}}}) {
            if (*layout == wanted) continue;
            VkImageMemoryBarrier &barrier = images[count++];
            barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            barrier.dstAccessMask = dst;
            barrier.oldLayout = *layout;
            barrier.newLayout = wanted;
            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = image;
            barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
            *layout = wanted;
        }
        VkMemoryBarrier vertices{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        vertices.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        vertices.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(command,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &vertices, 0, nullptr, count, images.data());
    }
    const auto written = [&](VkPipelineStageFlags from, VkAccessFlags made) {
        VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        barrier.srcAccessMask = made;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(command, from, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
    };
    const u32 across = NVxx::samples_across(surface.format) * surface.sixths;
    const u32 down = NVxx::samples_down(surface.format) * surface.sixths;
    const f32 size_x = static_cast<f32>(surface.width * surface.sixths / std::max(across, 1u));
    const f32 size_y = static_cast<f32>(surface.height * surface.sixths / std::max(down, 1u));
    const f32 view_x = static_cast<f32>(surface.width) * static_cast<f32>(surface.sixths) / static_cast<f32>(scale_one);
    const f32 view_y = static_cast<f32>(surface.height) * static_cast<f32>(surface.sixths) / static_cast<f32>(scale_one);
    box_push push{};
    push.slot = slot;
    push.total = copy_box_slots * 8;
    push.width = width;
    push.height = height;
    push.scale_x = size_x > 0.f ? view_x / size_x : 1.f;
    push.scale_y = size_y > 0.f ? view_y / size_y : 1.f;
    push.margin = 2u + static_cast<u32>(std::ceil(std::max(push.scale_x, push.scale_y)));
    if (!bounds_recorded) {
        VkMemoryBarrier transformed{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        transformed.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        transformed.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(bounds_command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
                             &transformed, 0, nullptr, 0, nullptr);
        vkCmdBindPipeline(bounds_command, VK_PIPELINE_BIND_POINT_COMPUTE, copy_bounds_pipeline);
        const std::array<VkDescriptorSet, 2> sets{copy_bounds_set, batch_vertex_set};
        vkCmdBindDescriptorSets(bounds_command, VK_PIPELINE_BIND_POINT_COMPUTE, copy_bounds_layout, 0,
                                static_cast<u32>(sets.size()), sets.data(), 0, nullptr);
        bounds_recorded = true;
    }
    for (size_t first = 0; first < box_ranges.size(); first += 12) {
        const u32 count = static_cast<u32>(std::min<size_t>(12, box_ranges.size() - first));
        u32 spans = 1;
        for (u32 i = 0; i < count; ++i) {
            push.range[i][0] = box_ranges[first + i].first;
            push.range[i][1] = box_ranges[first + i].second;
            spans = std::max(spans, (box_ranges[first + i].second + 1023) / 1024);
        }
        vkCmdPushConstants(bounds_command, copy_bounds_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
        vkCmdDispatch(bounds_command, count, spans, 1);
    }
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, copy_box_pipeline);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, copy_box_layout, 0, 1, &surface.box_set, 0, nullptr);
    push.mode = 1;
    vkCmdPushConstants(command, copy_box_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
    vkCmdDispatch(command, (width + 31) / 32, (height + 31) / 32, 1);
    if (copy_box_check) {
        written(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        push.mode = 2;
        vkCmdPushConstants(command, copy_box_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
        vkCmdDispatch(command, (width + 31) / 32, (height + 31) / 32, 1);
        ++box_checks;
    }
    VkImageMemoryBarrier readable{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    readable.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    readable.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    readable.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    readable.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    readable.srcQueueFamilyIndex = readable.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    readable.image = surface.copy;
    readable.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &readable);
    surface.copy_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    ++box_copies;
    return true;
}

NVxx_renderer::gpu_surface *NVxx_renderer::region_surface(const NVxx::graphics::tex_stage_t &stage, u32 &x, u32 &y) {
    const NVxx::texture_layout layout = NVxx::layout_of(stage);
    if (!layout.linear || layout.cube || layout.volume || !layout.width || !layout.height) return nullptr;
    gpu_surface *latest = nullptr;
    for (auto &[key, surface] : surfaces) {
        const u32 bytes = NVxx::surface_bytes(surface.format);
        if (!surface.drawn || !surface.color || surface.type != 1 || stage.offset <= surface.color_offset ||
            surface.pitch != layout.pitch || !bytes || NVxx::texel_bytes(layout.color) != bytes ||
            (latest && surface.drawn <= latest->drawn))
            continue;
        const u32 within = stage.offset - surface.color_offset, row = within / surface.pitch;
        const u32 column = (within % surface.pitch) / bytes;
        if ((within % surface.pitch) % bytes || column + layout.width > surface.width || row + layout.height > surface.height)
            continue;
        latest = &surface;
        x = column;
        y = row;
    }
    return latest && NVxx::texture_reads_target(layout.color, latest->format) ? latest : nullptr;
}

bool NVxx_renderer::region_stale(const gpu_surface &surface, u32 x, u32 y, u32 width, u32 height) const {
    for (const auto &r : surface.regions)
        if (r.x == x && r.y == y && r.width == width && r.height == height) return r.copied != surface.drawn;
    return true;
}

VkImageView NVxx_renderer::region_copy_view(VkCommandBuffer command, gpu_surface &surface, u32 x, u32 y, u32 width,
                                            u32 height, u32 color) {
    gpu_surface::region *found = nullptr;
    for (auto &r : surface.regions)
        if (r.x == x && r.y == y && r.width == width && r.height == height) found = &r;
    const u32 sixths = surface.sixths;
    const u32 x0 = scaled(x, sixths), y0 = scaled(y, sixths);
    const u32 region_w = scaled(x + width, sixths) - x0, region_h = scaled(y + height, sixths) - y0;
    // The part the surface's image holds: a swizzled texture over a target with a smaller clip reaches past it (draw),
    // and there the region stays clear.
    const u32 copy_w = std::min(region_w, scaled(surface.width, sixths) - std::min(x0, scaled(surface.width, sixths)));
    const u32 copy_h = std::min(region_h, scaled(surface.height, sixths) - std::min(y0, scaled(surface.height, sixths)));
    if (!copy_w || !copy_h) return VK_NULL_HANDLE;
    if (!found) {
        gpu_surface::region made{x, y, width, height};
        VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = VK_FORMAT_R8G8B8A8_UNORM;
        image.extent = {region_w, region_h, 1};
        image.mipLevels = image.arrayLayers = 1;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo allocation{};
        allocation.usage = VMA_MEMORY_USAGE_AUTO;
        VmaAllocation memory{};
        if (vmaCreateImage(allocator, &image, &allocation, &made.image, &memory, nullptr) != VK_SUCCESS)
            return VK_NULL_HANDLE;
        made.allocation = memory;
        made.copied = ~surface.drawn;
        surface.regions.push_back(made);
        found = &surface.regions.back();
    }
    if (found->copied != surface.drawn) {
        const VkImageLayout was = surface.color_layout;
        image_barrier(command, surface.color, VK_IMAGE_ASPECT_COLOR_BIT, surface.color_layout,
                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        const bool made = found->layout == VK_IMAGE_LAYOUT_UNDEFINED;
        image_barrier(command, found->image, VK_IMAGE_ASPECT_COLOR_BIT, found->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        if (made && (copy_w < region_w || copy_h < region_h)) {
            const VkClearColorValue clear{};
            const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(command, found->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &range);
            const VkMemoryBarrier cleared{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT,
                                          VK_ACCESS_TRANSFER_WRITE_BIT};
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &cleared,
                                 0, nullptr, 0, nullptr);
        }
        VkImageCopy copy{};
        copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.srcOffset = {static_cast<i32>(x0), static_cast<i32>(y0), 0};
        copy.extent = {copy_w, copy_h, 1};
        vkCmdCopyImage(command, surface.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, found->image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        image_barrier(command, found->image, VK_IMAGE_ASPECT_COLOR_BIT, found->layout,
                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        // Another stage of the same draw may read the whole.
        if (was == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
            image_barrier(command, surface.color, VK_IMAGE_ASPECT_COLOR_BIT, surface.color_layout, was);
        found->copied = surface.drawn;
    }
    const u32 order = copy_view_of(surface.format, color);
    VkImageView &view = found->views[order];
    if (view) return view;
    VkComponentMapping mapping{};
    copy_view_of(surface.format, color, &mapping);
    view = make_swizzled_view(found->image, VK_FORMAT_R8G8B8A8_UNORM, order ? mapping : VkComponentMapping{});
    return view;
}

VkImageView NVxx_renderer::wide_view(VkCommandBuffer command, gpu_surface &surface, u32 color) {
    const u32 width = surface.width, height = surface.height, layers = eye_layers();
    const u32 image_w = scaled(width, surface.sixths), image_h = scaled(height, surface.sixths);
    if (!surface.wide) {
        // Halvings while the next is still no smaller than the console's size: each a 2x2 average, exact at 2x, 4x
        // and 8x, whose last is then the console's size.
        u32 steps = 0;
        while ((image_w >> (steps + 1)) >= width && (image_h >> (steps + 1)) >= height) ++steps;
        VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = VK_FORMAT_R8G8B8A8_UNORM;
        image.extent = {width, height, 1};
        image.mipLevels = 1;
        image.arrayLayers = layers;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo allocation{};
        allocation.usage = VMA_MEMORY_USAGE_AUTO;
        VmaAllocation memory{};
        if (vmaCreateImage(allocator, &image, &allocation, &surface.wide, &memory, nullptr) != VK_SUCCESS) {
            surface.wide = VK_NULL_HANDLE;
            return VK_NULL_HANDLE;
        }
        surface.wide_allocation = memory;
        surface.wide_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (steps) {
            image.extent = {std::max(image_w >> 1, 1u), std::max(image_h >> 1, 1u), 1};
            image.mipLevels = steps;
            image.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            VmaAllocation step_memory{};
            if (vmaCreateImage(allocator, &image, &allocation, &surface.wide_steps, &step_memory, nullptr) != VK_SUCCESS) {
                surface.wide_steps = VK_NULL_HANDLE;
                return VK_NULL_HANDLE;
            }
            surface.wide_steps_allocation = step_memory;
        }
        surface.wide_step_count = steps;
        surface.wide_drawn = ~surface.drawn;
    }
    if (surface.wide_drawn != surface.drawn) {
        const VkImageLayout was = surface.color_layout;
        image_barrier(command, surface.color, VK_IMAGE_ASPECT_COLOR_BIT, surface.color_layout,
                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        const auto level_barrier = [&](u32 level, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst) {
            VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            barrier.srcAccessMask = src;
            barrier.dstAccessMask = dst;
            barrier.oldLayout = from;
            barrier.newLayout = to;
            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = surface.wide_steps;
            barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, level, 1, 0, layers};
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                                 nullptr, 1, &barrier);
        };
        const auto blit = [&](VkImage from, u32 from_level, u32 from_w, u32 from_h, VkImage to, u32 to_level, u32 to_w,
                              u32 to_h) {
            VkImageBlit region{};
            region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, from_level, 0, layers};
            region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, to_level, 0, layers};
            region.srcOffsets[1] = {static_cast<i32>(from_w), static_cast<i32>(from_h), 1};
            region.dstOffsets[1] = {static_cast<i32>(to_w), static_cast<i32>(to_h), 1};
            vkCmdBlitImage(command, from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                           &region, VK_FILTER_LINEAR);
        };
        VkImage last = surface.color;
        u32 last_level = 0, last_w = image_w, last_h = image_h;
        for (u32 step = 0; step < surface.wide_step_count; ++step) {
            const u32 w = std::max(image_w >> (step + 1), 1u), h = std::max(image_h >> (step + 1), 1u);
            level_barrier(step, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
            blit(last, last_level, last_w, last_h, surface.wide_steps, step, w, h);
            level_barrier(step, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            last = surface.wide_steps;
            last_level = step;
            last_w = w;
            last_h = h;
        }
        image_barrier(command, surface.wide, VK_IMAGE_ASPECT_COLOR_BIT, surface.wide_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        blit(last, last_level, last_w, last_h, surface.wide, 0, width, height);
        image_barrier(command, surface.wide, VK_IMAGE_ASPECT_COLOR_BIT, surface.wide_layout,
                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        // Another stage of the same draw may read the whole.
        if (was == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
            image_barrier(command, surface.color, VK_IMAGE_ASPECT_COLOR_BIT, surface.color_layout, was);
        surface.wide_drawn = surface.drawn;
    }
    VkComponentMapping mapping{};
    const u32 slot = sample_mapping(surface.format, color, mapping);
    VkImageView &view = surface.wide_views[slot];
    if (!view) view = make_swizzled_view(surface.wide, VK_FORMAT_R8G8B8A8_UNORM, slot ? mapping : VkComponentMapping{}, layers);
    return view;
}

void NVxx_renderer::destroy_sample_copy(gpu_surface &surface) {
    if (surface.box_set) vkFreeDescriptorSets(ctx->device, copy_box_pool, 1, &surface.box_set);
    if (surface.copy_store_view) vkDestroyImageView(ctx->device, surface.copy_store_view, nullptr);
    if (surface.check_view) vkDestroyImageView(ctx->device, surface.check_view, nullptr);
    if (surface.check) vmaDestroyImage(allocator, surface.check, static_cast<VmaAllocation>(surface.check_allocation));
    for (auto *views : {&surface.copy_views, &surface.copy_signed_views})
        for (VkImageView view : *views)
            if (view) vkDestroyImageView(ctx->device, view, nullptr);
    if (surface.copy) vmaDestroyImage(allocator, surface.copy, static_cast<VmaAllocation>(surface.copy_allocation));
    for (auto &r : surface.regions) {
        for (VkImageView view : r.views)
            if (view) vkDestroyImageView(ctx->device, view, nullptr);
        if (r.image) vmaDestroyImage(allocator, r.image, static_cast<VmaAllocation>(r.allocation));
    }
    for (VkImageView view : surface.wide_views)
        if (view) vkDestroyImageView(ctx->device, view, nullptr);
    if (surface.wide) vmaDestroyImage(allocator, surface.wide, static_cast<VmaAllocation>(surface.wide_allocation));
    if (surface.wide_steps)
        vmaDestroyImage(allocator, surface.wide_steps, static_cast<VmaAllocation>(surface.wide_steps_allocation));
    forget_sample_copy(surface);
}

// Drops the sample copy's handles without destroying them: a surface whose old image another record now owns.
void NVxx_renderer::forget_sample_copy(gpu_surface &surface) {
    surface.box_set = VK_NULL_HANDLE;
    surface.box_view = VK_NULL_HANDLE;
    surface.copy_store_view = VK_NULL_HANDLE;
    surface.check_view = VK_NULL_HANDLE;
    surface.check = VK_NULL_HANDLE;
    surface.check_allocation = nullptr;
    surface.check_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    surface.box = {};
    surface.copy_views = surface.copy_signed_views = {};
    surface.regions.clear();
    surface.copy = VK_NULL_HANDLE;
    surface.copy_allocation = nullptr;
    surface.copy_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    surface.wide = surface.wide_steps = VK_NULL_HANDLE;
    surface.wide_allocation = surface.wide_steps_allocation = nullptr;
    surface.wide_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    surface.wide_step_count = 0;
    surface.wide_drawn = 0;
    surface.wide_views = {};
}

NVxx_renderer::depth_target *NVxx_renderer::zeta_read_as_colour(const NVxx::graphics::tex_stage_t &stage, u32 *x,
                                                                 u32 *y) {
    const NVxx::texture_layout layout = NVxx::layout_of(stage);
    if (!layout.linear || layout.cube || NVxx::depth_texture_bits(layout.color) ||
        (NVxx::texel_bytes(layout.color) != 4 && layout.color != 0x35))
        return nullptr;
    depth_target *latest = nullptr;
    u32 at_x = 0, at_y = 0;
    for (auto &[key, depth] : depth_targets) {
        if (!depth.image || !depth.z24 || !depth.written || depth.zeta_pitch != layout.pitch ||
            stage.offset < depth.zeta_offset || (latest && depth.written <= latest->written))
            continue;
        const u32 within = stage.offset - depth.zeta_offset, column = within % layout.pitch / 4, row = within / layout.pitch;
        if (within && (!x || !y || within % layout.pitch % 4 || layout.color == 0x35 ||
                       column + layout.width > depth.width || row + layout.height > depth.height))
            continue;
        latest = &depth;
        at_x = column;
        at_y = row;
    }
    if (x) *x = at_x;
    if (y) *y = at_y;
    return latest;
}

bool NVxx_renderer::zeta_as_colour(VkCommandBuffer command, depth_target &depth, u32 x, u32 y) {
    if (depth.colour && depth.colour_written == depth.written && depth.colour_x == x && depth.colour_y == y) return true;
    if (!depth.colour) {
        VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = VK_FORMAT_R8G8B8A8_UNORM;
        image.extent = {scaled(depth.width, depth.sixths), scaled(depth.height, depth.sixths), 1};
        image.mipLevels = 1;
        image.arrayLayers = eye_layers();
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        VmaAllocationCreateInfo allocation{};
        allocation.usage = VMA_MEMORY_USAGE_AUTO;
        VmaAllocation made{};
        if (vmaCreateImage(allocator, &image, &allocation, &depth.colour, &made, nullptr) != VK_SUCCESS) {
            depth.colour = VK_NULL_HANDLE;
            return false;
        }
        depth.colour_allocation = made;
        depth.colour_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        depth.colour_view = stereo ? make_view(depth.colour, image.format, VK_IMAGE_ASPECT_COLOR_BIT,
                                               VK_IMAGE_VIEW_TYPE_2D_ARRAY, 2)
                                   : make_view(depth.colour, image.format, VK_IMAGE_ASPECT_COLOR_BIT);
    }
    if (!draw_zeta_words(command, depth, depth.colour, depth.colour_layout, depth.colour_view,
                         {scaled(depth.width, depth.sixths), scaled(depth.height, depth.sixths)}, false, false, x, y))
        return false;
    image_barrier(command, depth.colour, VK_IMAGE_ASPECT_COLOR_BIT, depth.colour_layout,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    depth.colour_written = depth.written;
    depth.colour_x = x;
    depth.colour_y = y;
    return true;
}

// Midtown Madness 3 reads its depth buffer as linear Y16 (35h) twice as wide, for its fog: each word's halves are
// two texels, kept to their 16 bits. At the render scale, as a target read as a texture is: left at the console's
// size, its texels went two to a pixel only at 1x, and scaled pixels read both halves in turn (the fog striped).
bool NVxx_renderer::zeta_as_y16(VkCommandBuffer command, depth_target &depth) {
    if (depth.y16 && depth.y16_written == depth.written) return true;
    if (!make_zeta_pipelines(depth.floating) || !zeta_y16_pipeline[depth.floating]) return false;
    if (!depth.y16) {
        VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = VK_FORMAT_R16_UNORM;
        image.extent = {scaled(depth.width, depth.sixths) * 2, scaled(depth.height, depth.sixths), 1};
        if (!fits_device(image.extent)) return false;
        image.mipLevels = 1;
        image.arrayLayers = eye_layers();
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        VmaAllocationCreateInfo allocation{};
        allocation.usage = VMA_MEMORY_USAGE_AUTO;
        VmaAllocation made{};
        if (vmaCreateImage(allocator, &image, &allocation, &depth.y16, &made, nullptr) != VK_SUCCESS) {
            depth.y16 = VK_NULL_HANDLE;
            return false;
        }
        depth.y16_allocation = made;
        depth.y16_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        depth.y16_view = stereo ? make_view(depth.y16, image.format, VK_IMAGE_ASPECT_COLOR_BIT,
                                            VK_IMAGE_VIEW_TYPE_2D_ARRAY, 2)
                                : make_view(depth.y16, image.format, VK_IMAGE_ASPECT_COLOR_BIT);
        // Luminance in each color channel, opaque.
        depth.y16_sample_view = make_swizzled_view(depth.y16, image.format,
                                                   {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
                                                    VK_COMPONENT_SWIZZLE_ONE},
                                                   eye_layers());
    }
    if (!draw_zeta_words(command, depth, depth.y16, depth.y16_layout, depth.y16_view,
                         {scaled(depth.width, depth.sixths) * 2, scaled(depth.height, depth.sixths)}, false, true))
        return false;
    image_barrier(command, depth.y16, VK_IMAGE_ASPECT_COLOR_BIT, depth.y16_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    depth.y16_written = depth.written;
    return true;
}

// The zeta buffer's words into an R8G8B8A8 image: their bytes as memory holds them, or as an A8R8G8B8 target does.
bool NVxx_renderer::draw_zeta_words(VkCommandBuffer command, depth_target &depth, VkImage into, VkImageLayout &layout,
                                    VkImageView view, VkExtent2D extent, bool argb, bool y16, u32 x, u32 y) {
    if (!make_zeta_pipelines(depth.floating)) return false;
    const VkDescriptorSet set = make_zeta_descriptor(depth.sample_view, depth.stencil_view);
    if (!set) return false;
    image_barrier(command, depth.image, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, depth.layout,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    image_barrier(command, into, VK_IMAGE_ASPECT_COLOR_BIT, layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo colour{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    colour.imageView = view;
    colour.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    colour.loadOp = argb ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    colour.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea.extent = extent;
    rendering.layerCount = 1;
    rendering.viewMask = stereo ? 3u : 0u;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &colour;
    ctx->CmdBeginRendering(command, &rendering);
    const VkViewport viewport{0, 0, static_cast<f32>(extent.width), static_cast<f32>(extent.height), 0, 1};
    vkCmdSetViewport(command, 0, 1, &viewport);
    vkCmdSetScissor(command, 0, 1, &rendering.renderArea);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS,
                      y16 ? zeta_y16_pipeline[depth.floating] : zeta_colour_pipeline[depth.floating]);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, zeta_layout, zeta_set, 1, &set, 0, nullptr);
    // The words from (x, y) on, at the render scale.
    const u32 push[4]{argb, depth.sixths != scale_one ? 1u : 0u, scaled(x, depth.sixths), scaled(y, depth.sixths)};
    vkCmdPushConstants(command, zeta_layout, zeta_stages, 0, sizeof push, push);
    vkCmdDraw(command, 3, 1, 0, 0);
    ctx->CmdEndRendering(command);
    return true;
}

void NVxx_renderer::find_zeta_pairs() {
    for (auto &[depth_key, depth] : depth_targets)
        for (auto &[key, surface] : surfaces)
            if (depth.z24 && zeta_pairs_with(depth, surface) && surface_pixel_bytes(surface.format) == 4 &&
                depth.zeta_offset == surface.color_offset && depth.zeta_pitch == surface.pitch)
                depth.under_colour = surface.over_zeta = true;
}

// A color target holds a zeta buffer's words pixel for pixel when both lie the same way in memory: a linear target, or
// a swizzled one over a zeta buffer a swizzled target draws with (its zeta buffer is swizzled as its color is).
bool NVxx_renderer::zeta_pairs_with(const depth_target &depth, const gpu_surface &colour) const {
    if (colour.type == 1) return true;
    if (colour.type != 2) return false;
    for (const auto &[key, surface] : surfaces)
        if (surface.type == 2 && surface.depth == &depth) return true;
    return false;
}

// A target over a zeta buffer's memory holds the depth and stencil last drawn there.
void NVxx_renderer::take_zeta_colour(VkCommandBuffer command, gpu_surface &target) {
    depth_target *latest = nullptr;
    for (auto &[key, depth] : depth_targets)
        if (depth.image && depth.z24 && depth.zeta_offset == target.color_offset && depth.zeta_pitch == target.pitch &&
            depth.sixths == target.sixths && depth.written > target.drawn && (!latest || depth.written > latest->written))
            latest = &depth;
    if (!latest) return;
    const VkExtent2D extent{std::min(scaled(latest->width, latest->sixths), scaled(target.width, target.sixths)),
                            std::min(scaled(latest->height, latest->sixths), scaled(target.height, target.sixths))};
    if (!draw_zeta_words(command, *latest, target.color, target.color_layout,
                         stereo ? target.color_eyes_view : target.color_view, extent, true))
        return;
    target.drawn = latest->written;
    ++target.other_writes;
    target.channels = 0;
}

NVxx_renderer::gpu_surface *NVxx_renderer::colour_over_zeta(depth_target &depth) {
    if (!depth.image || !depth.z24) return nullptr;
    gpu_surface *latest = nullptr;
    for (auto &[key, surface] : surfaces)
        if (surface.color && surface.color_offset == depth.zeta_offset && surface.pitch == depth.zeta_pitch &&
            zeta_pairs_with(depth, surface) && surface_pixel_bytes(surface.format) == 4 && surface.drawn > depth.written &&
            (!latest || surface.drawn > latest->drawn))
            latest = &surface;
    return latest;
}

// The zeta buffer: depth (Z, bits 31:8: alpha, red and green), stencil (bits 7:0: blue). What the target's channel
// writes left alone is the buffer's already.
void NVxx_renderer::colour_as_zeta(VkCommandBuffer command, depth_target &depth, gpu_surface &colour) {
    if (!make_zeta_pipelines(depth.floating)) return;
    const VkDescriptorSet set = make_zeta_descriptor(colour.color_sample_view, VK_NULL_HANDLE);
    if (!set) return;
    image_barrier(command, colour.color, VK_IMAGE_ASPECT_COLOR_BIT, colour.color_layout,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    image_barrier(command, depth.image, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, depth.layout,
                  VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo zeta{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    zeta.imageView = stereo ? depth.eyes_view : depth.view;
    zeta.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    zeta.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    zeta.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea.extent = {std::min(scaled(depth.width, depth.sixths), scaled(colour.width, colour.sixths)),
                                   std::min(scaled(depth.height, depth.sixths), scaled(colour.height, colour.sixths))};
    rendering.layerCount = 1;
    rendering.viewMask = stereo ? 3u : 0u;
    rendering.pDepthAttachment = &zeta;
    rendering.pStencilAttachment = &zeta;
    ctx->CmdBeginRendering(command, &rendering);
    const VkViewport viewport{0, 0, static_cast<f32>(rendering.renderArea.extent.width), static_cast<f32>(rendering.renderArea.extent.height),
                              0, 1};
    vkCmdSetViewport(command, 0, 1, &viewport);
    vkCmdSetScissor(command, 0, 1, &rendering.renderArea);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, zeta_layout, zeta_set, 1, &set, 0, nullptr);
    u32 push[2]{0, 0};
    if (colour.channels & 0x01010100u) {
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, colour_zeta_depth_pipeline[depth.floating]);
        vkCmdPushConstants(command, zeta_layout, zeta_stages, 0, sizeof push, push);
        vkCmdDraw(command, 3, 1, 0, 0);
    }
    if (colour.channels & 1u) {
        VkClearAttachment clear{VK_IMAGE_ASPECT_STENCIL_BIT};
        const VkClearRect rect{rendering.renderArea, 0, 1};
        vkCmdClearAttachments(command, 1, &clear, 1, &rect);
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, colour_zeta_stencil_pipeline);
        vkCmdSetStencilReference(command, VK_STENCIL_FACE_FRONT_AND_BACK, 0xff);
        push[0] = 1;
        for (u32 bit = 0; bit < 8; ++bit) {
            push[1] = bit;
            vkCmdSetStencilWriteMask(command, VK_STENCIL_FACE_FRONT_AND_BACK, 1u << bit);
            vkCmdPushConstants(command, zeta_layout, zeta_stages, 0, sizeof push, push);
            vkCmdDraw(command, 3, 1, 0, 0);
        }
    }
    ctx->CmdEndRendering(command);
    depth.written = colour.drawn;
    colour.channels = 0;
}

VkDescriptorSet NVxx_renderer::pixel_set_of(gpu_surface &target) {
    if (target.pixel_set || !pixel_layout || !target.color_view) return target.pixel_set;
    VkDescriptorSetAllocateInfo allocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocation.descriptorSetCount = 1;
    allocation.pSetLayouts = &pixel_layout;
    for (size_t pool = 0;; ++pool) {
        if (pool == pixel_pools.size()) {
            const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 256};
            VkDescriptorPoolCreateInfo create{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            create.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
            create.maxSets = 256;
            create.poolSizeCount = 1;
            create.pPoolSizes = &size;
            VkDescriptorPool made{};
            if (vkCreateDescriptorPool(ctx->device, &create, nullptr, &made) != VK_SUCCESS) return {};
            pixel_pools.push_back(made);
        }
        allocation.descriptorPool = pixel_pools[pool];
        if (vkAllocateDescriptorSets(ctx->device, &allocation, &target.pixel_set) == VK_SUCCESS) {
            target.pixel_pool = pixel_pools[pool];
            break;
        }
        target.pixel_set = VK_NULL_HANDLE;
        if (pool + 1 == pixel_pools.size() && pool >= 64) return {};
    }
    const VkDescriptorImageInfo image{VK_NULL_HANDLE, target.color_view, VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = target.pixel_set;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
    write.pImageInfo = &image;
    vkUpdateDescriptorSets(ctx->device, 1, &write, 0, nullptr);
    return target.pixel_set;
}

void NVxx_renderer::destroy_surface(gpu_surface &surface) {
    if (gpu_surface *twin = surface.twin) {
        surface.twin = nullptr;
        destroy_surface(*twin);
        delete twin;
    }
    if (surface.pixel_set) vkFreeDescriptorSets(ctx->device, surface.pixel_pool, 1, &surface.pixel_set);
    if (surface.color_view) vkDestroyImageView(ctx->device, surface.color_view, nullptr);
    if (surface.color_sample_view) vkDestroyImageView(ctx->device, surface.color_sample_view, nullptr);
    if (surface.color_eyes_view) vkDestroyImageView(ctx->device, surface.color_eyes_view, nullptr);
    if (surface.color_right_view) vkDestroyImageView(ctx->device, surface.color_right_view, nullptr);
    for (VkImageView view : surface.color_order_views)
        if (view) vkDestroyImageView(ctx->device, view, nullptr);
    if (surface.color)
        vmaDestroyImage(allocator, surface.color,
                        static_cast<VmaAllocation>(surface.color_allocation));
    if (surface.resolve)
        vmaDestroyImage(allocator, surface.resolve, static_cast<VmaAllocation>(surface.resolve_allocation));
    destroy_sample_copy(surface);
    surface = {};
}

bool NVxx_renderer::fits_device(VkExtent3D extent) const {
    const u32 largest = ctx->props.limits.maxImageDimension2D;
    return extent.width <= largest && extent.height <= largest;
}

void NVxx_renderer::note_read(gpu_surface &source, gpu_surface &target, const NVxx::graphics::draw_capture_t &draw) {
    source.used.read = true;
    const bool rectangle = draw.records >= 3 && draw.records <= 6 && draw.parts.empty();
    if (!rectangle) source.used.scene_read = true;
    if (source.used.fed || static_cast<u64>(source.width) * 10 >= static_cast<u64>(target.width) * 19 ||
        static_cast<u64>(source.height) * 10 >= static_cast<u64>(target.height) * 19)
        target.used.fed = true;
    if (!rectangle || &source == &target) return;
    if (static_cast<u64>(target.width) * target.height > static_cast<u64>(source.width) * source.height) {
        source.used.drawn_back = true;
    } else if (tiny_size(target.width, target.height, target.zeta_offset)) {
        source.used.reader_offset = target.color_offset;
        source.used.reader_width = target.width;
        source.used.reader_height = target.height;
    }
}

void NVxx_renderer::end_usage_frame() {
    if (!initialized) return;
    if (detecting()) {
        const auto reader_of = [&](const gpu_surface &surface) -> const gpu_surface * {
            if (!surface.used.reader_width) return nullptr;
            for (const auto &[key, other] : surfaces)
                if (other.color_offset == surface.used.reader_offset && other.width == surface.used.reader_width &&
                    other.height == surface.used.reader_height && other.color)
                    return &other;
            return nullptr;
        };
        for (auto &[key, surface] : surfaces) {
            if (!surface.used.written || !surface.color) continue;
            bool back = false;
            const gpu_surface *at = &surface;
            for (u32 step = 0; step < 8 && at && !back; ++step, at = reader_of(*at)) back = at->used.drawn_back;
            const bool probe = static_cast<u64>(surface.width) * surface.height <= 32u * 32u && !surface.used.read;
            const bool tiny = tiny_size(surface.width, surface.height, surface.zeta_offset) && !surface.used.other_shapes &&
                              surface.used.fed && !surface.used.scene_read && (back || probe) && !shares_memory(surface);
            tiny_verdicts[usage_key_of(surface)] = tiny;
            if (tiny == surface.tiny) continue;
            surface.tiny = tiny;
            if (surface.sixths != surface_sixths(surface) && !remake_surface(surface, surface_sixths(surface)))
                surface.tiny = !tiny;
        }
    }
    for (auto &[key, surface] : surfaces) surface.used = {};
}

// end_usage_frame's rules over the batch's commands before they are drawn: a stage that reads a target reads the one
// drawn last at its offset, in the batch so far or before it. A target the batch draws back over a larger one (itself,
// or through the small targets it is drawn into) is tiny now; one it draws with other shapes, reads from scene geometry
// or feeds from no shrink is not. One the batch leaves undecided (its draw-back in a later batch) keeps its verdict.
void NVxx_renderer::look_ahead_tiny(const std::vector<NVxx::graphics::render_command> &commands,
                                    const std::vector<u8> &sampled) {
    struct usage {
        bool written{}, other_shapes{}, fed{}, read{}, scene_read{}, drawn_back{};
        gpu_surface *reader{};
    };
    std::unordered_map<gpu_surface *, usage> used;
    std::unordered_map<u32, gpu_surface *> newest; // by offset: the target drawn last there, as the batch draws
    const auto source_at = [&](const NVxx::graphics::tex_stage_t &stage) -> gpu_surface * {
        const u32 color = NVxx::layout_of(stage).color;
        gpu_surface *found = nullptr;
        if (const auto at = newest.find(stage.offset); at != newest.end()) found = at->second;
        else found = newest[stage.offset] = latest_drawn(stage.offset); // the batch's draws there replace it
        return found && found->color && NVxx::texture_reads_target(color, found->format) ? found : nullptr;
    };
    for (size_t i = 0; i < commands.size(); ++i) {
        const auto *draw = std::get_if<NVxx::graphics::draw_capture_t>(&commands[i]);
        if (!draw) continue;
        gpu_surface *target = find_surface(draw->surface_state);
        if (!target || !target->color) continue;
        const bool rectangle = draw->records >= 3 && draw->records <= 6 && draw->parts.empty();
        const u8 reads = sampled.size() == commands.size() ? sampled[i] : 0xff;
        for (u32 n = 0; n < 4; ++n) {
            const auto &stage = draw->stages[n];
            if (!((reads >> n) & 1) || !(stage.control0 & (1u << 30))) continue;
            gpu_surface *source = source_at(stage);
            if (!source) continue;
            usage &from = used[source], &to = used[target];
            from.read = true;
            if (!rectangle) from.scene_read = true;
            if (from.fed || static_cast<u64>(source->width) * 10 >= static_cast<u64>(target->width) * 19 ||
                static_cast<u64>(source->height) * 10 >= static_cast<u64>(target->height) * 19)
                to.fed = true;
            if (!rectangle || source == target) continue;
            if (static_cast<u64>(target->width) * target->height > static_cast<u64>(source->width) * source->height)
                from.drawn_back = true;
            else if (tiny_size(target->width, target->height, target->zeta_offset))
                from.reader = target;
        }
        usage &mine = used[target];
        mine.written = true;
        if (!rectangle) mine.other_shapes = true;
        newest[target->color_offset] = target;
    }
    for (auto &[surface, use] : used) {
        if (!use.written) continue;
        bool back = false;
        const usage *at = &use;
        for (u32 step = 0; step < 8 && at && !back; ++step) {
            back = at->drawn_back;
            const auto next = at->reader ? used.find(at->reader) : used.end();
            at = next == used.end() ? nullptr : &next->second;
        }
        const bool fits = tiny_size(surface->width, surface->height, surface->zeta_offset) && !shares_memory(*surface);
        bool tiny = surface->tiny;
        if (!fits || use.other_shapes || use.scene_read) tiny = false;
        else if (use.fed && back) tiny = true;
        else continue; // the batch does not settle it
        if (tiny == surface->tiny) continue;
        surface->tiny = tiny;
        if (surface->sixths != surface_sixths(*surface) && !remake_surface(*surface, surface_sixths(*surface)))
            surface->tiny = !tiny;
    }
}

bool NVxx_renderer::shares_memory(const gpu_surface &surface) const {
    if (surface.over_zeta || surface.smaller_alias || surface.format_alias || surface.row_inner) return true;
    for (const auto &[key, other] : surfaces)
        if (&other != &surface && other.color_offset == surface.color_offset) return true;
    for (const auto &[key, depth] : depth_targets)
        if (depth.image && depth.zeta_offset == surface.color_offset) return true;
    return false;
}

// Its image again at another scale, with what it holds (blitted); the old image goes once the GPU is past it.
bool NVxx_renderer::remake_surface(gpu_surface &surface, u32 sixths) {
    gpu_surface was = surface;
    was.twin = nullptr; // stays with surface; the deferred destroy below takes only the old image
    surface.color = VK_NULL_HANDLE;
    surface.color_view = surface.color_sample_view = surface.color_eyes_view = surface.color_right_view = VK_NULL_HANDLE;
    surface.color_order_views = {};
    surface.color_allocation = nullptr;
    surface.resolve = VK_NULL_HANDLE;
    surface.resolve_allocation = nullptr;
    surface.resolve_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    surface.pixel_set = VK_NULL_HANDLE;
    surface.pixel_pool = VK_NULL_HANDLE;
    forget_sample_copy(surface);
    if (!make_color_image(surface, surface.width, surface.height, sixths)) {
        gpu_surface *const twin = surface.twin;
        surface = was;
        surface.twin = twin;
        return false;
    }
    VkCommandBuffer command = begin_command();
    image_barrier(command, was.color, VK_IMAGE_ASPECT_COLOR_BIT, was.color_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    image_barrier(command, surface.color, VK_IMAGE_ASPECT_COLOR_BIT, surface.color_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageBlit blit{};
    blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, eye_layers()};
    blit.srcOffsets[1] = {static_cast<i32>(scaled(was.width, was.sixths)), static_cast<i32>(scaled(was.height, was.sixths)), 1};
    blit.dstOffsets[1] = {static_cast<i32>(scaled(surface.width, surface.sixths)),
                          static_cast<i32>(scaled(surface.height, surface.sixths)), 1};
    vkCmdBlitImage(command, was.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, surface.color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                   &blit, VK_FILTER_LINEAR);
    submit_and_wait(command);
    if (display_surface == &surface) display_view = surface.color_view;
    last_surface = nullptr;
    defer_destroy([this, old = was]() mutable { destroy_surface(old); });
    return true;
}

void NVxx_renderer::untiny_at(u32 offset, const gpu_surface *except) {
    for (auto &[key, surface] : surfaces)
        if (surface.tiny && surface.color_offset == offset && &surface != except) {
            surface.tiny = false;
            if (surface.sixths != render_sixths) remake_surface(surface, render_sixths);
        }
}

void NVxx_renderer::fit_commands(const std::vector<NVxx::graphics::render_command> &commands) {
    if (!initialized) return;
    const u32 largest = ctx->props.limits.maxImageDimension2D;
    for (const auto &command : commands) {
        if (std::holds_alternative<NVxx::graphics::report_capture_t>(command) || NVxx::alike_last(command)) continue;
        const auto &state = NVxx::command_surface(command);
        const u32 side = std::max(NVxx::surface_width(state), NVxx::surface_height(state));
        if (!side || static_cast<u64>(side) * fit_sixths <= static_cast<u64>(largest) * scale_one) continue;
        fit_sixths = std::max<u32>(scale_one, static_cast<u32>(static_cast<u64>(largest) * scale_one / side));
        if (requested_sixths > fit_sixths)
            std::fprintf(stderr, "[nvxx] render scale held to %.3gx: a %ux%u target fits the GPU's largest image (%u) no larger\n",
                         static_cast<f64>(fit_sixths) / scale_one, NVxx::surface_width(state), NVxx::surface_height(state), largest);
    }
}

void NVxx_renderer::render_scale_now() {
    last_surface = nullptr;
    if (!initialized) return;
    const u32 sixths = std::min(requested_sixths, fit_sixths);
    if (sixths == render_sixths && requested_tiny_scaled == tiny_scaled && requested_draw_both == draw_both) return;
    struct census_time {
        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        ~census_time() {
            jsm::render_census.scale_change_ns.store(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
            jsm::render_census.scale_changes.fetch_add(1, std::memory_order_release);
        }
    } census;
    finish_render();
    render_sixths = sixths;
    tiny_scaled = requested_tiny_scaled;
    draw_both = requested_draw_both;
    drop_twins();
    std::vector<gpu_surface> old;
    VkCommandBuffer command = begin_command();
    for (auto &[key, surface] : surfaces) {
        const u32 sixths_now = surface_sixths(surface);
        if (!surface.color || surface.sixths == sixths_now) continue;
        gpu_surface was = surface;
        surface.color = VK_NULL_HANDLE;
        surface.color_view = surface.color_sample_view = VK_NULL_HANDLE;
        surface.color_eyes_view = surface.color_right_view = VK_NULL_HANDLE;
        surface.color_order_views = {};
        surface.color_allocation = nullptr;
        surface.resolve = VK_NULL_HANDLE;
        surface.resolve_allocation = nullptr;
        surface.resolve_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        // The old image's sample copy, its views, check image and box set go with it (destroy_sample_copy below).
        forget_sample_copy(surface);
        surface.pixel_set = VK_NULL_HANDLE;
        surface.pixel_pool = VK_NULL_HANDLE;
        if (!make_color_image(surface, surface.width, surface.height, sixths_now)) {
            surface = was;
            continue;
        }
        image_barrier(command, was.color, VK_IMAGE_ASPECT_COLOR_BIT, was.color_layout,
                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        image_barrier(command, surface.color, VK_IMAGE_ASPECT_COLOR_BIT, surface.color_layout,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit blit{};
        blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, eye_layers()};
        blit.srcOffsets[1] = {static_cast<i32>(scaled(was.width, was.sixths)), static_cast<i32>(scaled(was.height, was.sixths)), 1};
        blit.dstOffsets[1] = {static_cast<i32>(scaled(surface.width, surface.sixths)), static_cast<i32>(scaled(surface.height, surface.sixths)), 1};
        vkCmdBlitImage(command, was.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, surface.color,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
        if (display_surface == &surface) display_view = surface.color_view;
        old.push_back(was);
    }
    submit_and_wait(command);
    hold_target_pools();
    for (gpu_surface &was : old) destroy_surface(was);
    // Depth targets keep their depths and stencil too: a game may draw a buffer once and only read it after (Links
    // 2004 draws its shadow map at a hole's start and samples it all through the hole).
    std::vector<std::pair<depth_target, depth_target *>> carried;
    VkCommandBuffer carry = begin_command();
    for (auto &[key, depth] : depth_targets) {
        if (!depth.image || depth.sixths == render_sixths) continue;
        const depth_target was = depth;
        depth = {};
        depth.zeta_offset = was.zeta_offset;
        depth.zeta_pitch = was.zeta_pitch;
        depth.z24 = was.z24;
        depth.floating = was.floating;
        depth.under_colour = was.under_colour;
        depth.width = was.width;
        depth.height = was.height;
        depth.written = was.written;
        if (!make_depth_image(depth, carry)) {
            depth = was;
            continue;
        }
        carried.emplace_back(was, &depth);
    }
    // The clears land before the carries write the same images.
    VkMemoryBarrier cleared{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    cleared.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    cleared.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(carry, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &cleared,
                         0, nullptr, 0, nullptr);
    if (carried.empty()) {
        submit_and_wait(carry);
        return;
    }
    VkFormatProperties properties{};
    vkGetPhysicalDeviceFormatProperties(ctx->phys, VK_FORMAT_D32_SFLOAT_S8_UINT, &properties);
    constexpr VkFormatFeatureFlags blit_both = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    const bool blits = (properties.optimalTilingFeatures & blit_both) == blit_both;
    std::vector<gpu_surface> words;
    // Room for each carried target's two word images first: old_words and new_words are references into words, and a
    // reallocation between taking them would leave the first one pointing at freed memory.
    words.reserve(2 * carried.size());
    for (auto &[was, depth] : carried) {
        const VkImageAspectFlags both = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        const VkOffset3D from{static_cast<i32>(scaled(was.width, was.sixths)), static_cast<i32>(scaled(was.height, was.sixths)), 1};
        const VkOffset3D to{static_cast<i32>(scaled(depth->width, depth->sixths)),
                            static_cast<i32>(scaled(depth->height, depth->sixths)), 1};
        if (blits) {
            // Depths are blitted nearest (the one filter a depth format blits with).
            image_barrier(carry, was.image, both, was.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            image_barrier(carry, depth->image, both, depth->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkImageBlit blit{};
            blit.srcSubresource = blit.dstSubresource = {both, 0, 0, eye_layers()};
            blit.srcOffsets[1] = from;
            blit.dstOffsets[1] = to;
            vkCmdBlitImage(carry, was.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, depth->image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
            continue;
        }
        // Else through its Z24S8 words: drawn into a colour image at the old scale, scaled nearest (words are not
        // to be filtered), and drawn into the new image as a zeta buffer's colour image is.
        gpu_surface &old_words = words.emplace_back(), &new_words = words.emplace_back();
        if (!make_color_image(old_words, was.width, was.height, was.sixths) ||
            !make_color_image(new_words, depth->width, depth->height, depth->sixths))
            continue;
        depth_target source = was;
        if (!draw_zeta_words(carry, source, old_words.color, old_words.color_layout, old_words.color_view,
                             {static_cast<u32>(from.x), static_cast<u32>(from.y)}, true, false, 0, 0))
            continue;
        image_barrier(carry, old_words.color, VK_IMAGE_ASPECT_COLOR_BIT, old_words.color_layout,
                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        image_barrier(carry, new_words.color, VK_IMAGE_ASPECT_COLOR_BIT, new_words.color_layout,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit blit{};
        blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, eye_layers()};
        blit.srcOffsets[1] = from;
        blit.dstOffsets[1] = to;
        vkCmdBlitImage(carry, old_words.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, new_words.color,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
        new_words.channels = 0x01010101u;
        new_words.drawn = was.written;
        colour_as_zeta(carry, *depth, new_words);
    }
    hold_target_pools();
    submit_and_wait(carry);
    for (auto &[was, depth] : carried) {
        depth_target gone = was;
        destroy_depth(gone);
    }
    for (gpu_surface &surface : words) destroy_surface(surface);
}

bool NVxx_renderer::make_resolve_image(gpu_surface &surface) {
    if (surface.resolve) return true;
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = VK_FORMAT_R8G8B8A8_UNORM;
    image.extent = {surface.width, surface.height, 1};
    image.mipLevels = image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    VmaAllocationCreateInfo allocation{};
    allocation.usage = VMA_MEMORY_USAGE_AUTO;
    VmaAllocation made{};
    if (vmaCreateImage(allocator, &image, &allocation, &surface.resolve, &made, nullptr) != VK_SUCCESS) {
        surface.resolve = VK_NULL_HANDLE;
        return false;
    }
    surface.resolve_allocation = made;
    surface.resolve_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return true;
}

bool NVxx_renderer::resolve_surface(VkCommandBuffer command, gpu_surface &surface) {
    if (!make_resolve_image(surface)) return false;
    image_barrier(command, surface.color, VK_IMAGE_ASPECT_COLOR_BIT, surface.color_layout,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    image_barrier(command, surface.resolve, VK_IMAGE_ASPECT_COLOR_BIT, surface.resolve_layout,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageBlit blit{};
    blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {static_cast<i32>(scaled(surface.width, surface.sixths)), static_cast<i32>(scaled(surface.height, surface.sixths)), 1};
    blit.dstOffsets[1] = {static_cast<i32>(surface.width), static_cast<i32>(surface.height), 1};
    vkCmdBlitImage(command, surface.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, surface.resolve,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
    image_barrier(command, surface.resolve, VK_IMAGE_ASPECT_COLOR_BIT, surface.resolve_layout,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    return true;
}

bool NVxx_renderer::load_surface_rgba(gpu_surface &surface, const u32 *pixels) {
    // The console-size copy takes the pixels as they are (Draw both).
    if (surface.twin)
        surface.twin_valid = write_image_rgba(surface.twin->color, surface.twin->color_layout, surface.width, surface.height, pixels,
                                              eye_layers());
    if (surface.sixths == scale_one)
        return write_image_rgba(surface.color, surface.color_layout, surface.width, surface.height, pixels, eye_layers());
    if (!make_resolve_image(surface) ||
        !write_image_rgba(surface.resolve, surface.resolve_layout, surface.width, surface.height, pixels)) return false;
    VkCommandBuffer command = begin_command();
    image_barrier(command, surface.resolve, VK_IMAGE_ASPECT_COLOR_BIT, surface.resolve_layout,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    image_barrier(command, surface.color, VK_IMAGE_ASPECT_COLOR_BIT, surface.color_layout,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    std::array<VkImageBlit, 2> blits{};
    for (u32 eye = 0; eye < eye_layers(); ++eye) {
        VkImageBlit &blit = blits[eye];
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, eye, 1};
        blit.srcOffsets[1] = {static_cast<i32>(surface.width), static_cast<i32>(surface.height), 1};
        blit.dstOffsets[1] = {static_cast<i32>(scaled(surface.width, surface.sixths)), static_cast<i32>(scaled(surface.height, surface.sixths)), 1};
    }
    vkCmdBlitImage(command, surface.resolve, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, surface.color,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, eye_layers(), blits.data(), VK_FILTER_NEAREST);
    submit_transfer(command);
    return true;
}

bool NVxx_renderer::read_surface_pixels(gpu_surface &surface, u32 *destination) {
    // Draw both: what the CPU reads of a small target is its console-size copy.
    if (surface.twin && surface.twin_valid && mirroring())
        return read_image_rgba(surface.twin->color, surface.twin->color_layout, surface.width, surface.height, destination);
    if (surface.sixths == scale_one)
        return read_image_rgba(surface.color, surface.color_layout, surface.width, surface.height, destination);
    VkCommandBuffer command = begin_command();
    const bool resolved = resolve_surface(command, surface);
    submit_and_wait(command);
    return resolved && read_image_rgba(surface.resolve, surface.resolve_layout, surface.width, surface.height, destination);
}

void NVxx_renderer::measure_surfaces(const std::vector<NVxx::graphics::render_command> &commands) {
    surface_extents.clear();
    last_surface = nullptr;
    for (const auto &command : commands) {
        if (std::holds_alternative<NVxx::graphics::report_capture_t>(command)) continue;
        const auto &state = NVxx::command_surface(command);
        if (!state.clip_w || !state.clip_h) continue;
        auto &extent = surface_extents[surface_key{state.color_offset, state.zeta_offset, 0, 0,
                                                   state.pitch, state.zeta_pitch,
                                                   NVxx::target_format(state.format), 0}];
        extent.first = std::max(extent.first, NVxx::surface_width(state));
        extent.second = std::max(extent.second, NVxx::surface_height(state));
    }
}

bool NVxx_renderer::read_image_rgba(VkImage image, VkImageLayout &layout,
                                         u32 width, u32 height,
                                         u32 *destination) {
    if (!image || !destination || !width || !height) return false;
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(width) * height * 4;
    VkBuffer buffer{};
    VmaAllocation allocation{};
    VmaAllocationInfo allocation_info{};
    VkBufferCreateInfo create{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    create.size = bytes;
    create.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo host{};
    host.usage = VMA_MEMORY_USAGE_AUTO;
    host.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT |
                 VMA_ALLOCATION_CREATE_MAPPED_BIT;
    if (vmaCreateBuffer(allocator, &create, &host, &buffer, &allocation,
                        &allocation_info) != VK_SUCCESS)
        return false;
    VkCommandBuffer command = begin_command();
    image_barrier(command, image, VK_IMAGE_ASPECT_COLOR_BIT, layout,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {width, height, 1};
    vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           buffer, 1, &copy);
    image_barrier(command, image, VK_IMAGE_ASPECT_COLOR_BIT, layout,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    submit_and_wait(command);
    vmaInvalidateAllocation(allocator, allocation, 0, bytes);
    std::memcpy(destination, allocation_info.pMappedData, static_cast<size_t>(bytes));
    vmaDestroyBuffer(allocator, buffer, allocation);
    return true;
}

bool NVxx_renderer::read_surface_rgba(u32 address,
                                           std::vector<u32> &destination,
                                           u32 &width, u32 &height) {
    finish_render();
    gpu_surface *surface = find_color_surface(address);
    if (!surface) return false;
    width = surface->width;
    height = surface->height;
    destination.resize(static_cast<size_t>(width) * height);
    return read_surface_pixels(*surface, destination.data());
}

void NVxx_renderer::forget_images() {
    if (!initialized) return;
    finish_render();
    vkDeviceWaitIdle(ctx->device);
    collect_retired();
    for (auto &[key, texture] : textures) destroy_texture(texture);
    textures.clear();
    for (auto &[key, surface] : surfaces) destroy_surface(surface);
    surfaces.clear();
    last_surface = nullptr;
    destroy_mip_chains();
    destroy_cube_images();
    for (auto &[key, depth] : depth_targets) destroy_depth(depth);
    depth_targets.clear();
    surface_extents.clear();
    display_candidate = display_surface = nullptr;
    display_view = VK_NULL_HANDLE;
    // Nor what the frames before learned of the draws that read their target away from the pixel (target_blend_for):
    // a replay draws them as a first frame would.
    target_kinds.clear();
    far_kinds.clear();
    if (far_reads.map) {
        std::memset(far_reads.map, 0, far_reads.capacity);
        vmaFlushAllocation(allocator, static_cast<VmaAllocation>(far_reads.allocation), 0, VK_WHOLE_SIZE);
    }
}

void NVxx_renderer::take_textures(NVxx::render_batch &batch) {
    if (!initialized) return;
    finish_render();
    apply_textures(batch);
}

// Targets at one address and zeta come in the order they were last drawn, the latest last, so a listing that names them
// by address alone (inspect-replay's files) ends with the pixels drawn last there; and in an order of their own
// whatever the map's, which depends on what the process held before.
std::vector<NVxx_renderer::target_info> NVxx_renderer::held_targets() const {
    std::vector<std::pair<target_info, u64>> held;
    for (const auto &[key, surface] : surfaces)
        if (surface.color)
            held.push_back({{surface.color_offset, surface.zeta_offset, surface.pitch,
                             surface.depth ? surface.depth->zeta_pitch : 0, surface.format, surface.type, surface.width,
                             surface.height},
                            surface.drawn});
    std::sort(held.begin(), held.end(), [](const auto &a, const auto &b) {
        const target_info &x = a.first, &y = b.first;
        return std::tie(x.color_offset, x.zeta_offset, a.second, x.width, x.height, x.pitch, x.format, x.type, x.zeta_pitch) <
               std::tie(y.color_offset, y.zeta_offset, b.second, y.width, y.height, y.pitch, y.format, y.type, y.zeta_pitch);
    });
    std::vector<target_info> targets;
    targets.reserve(held.size());
    for (const auto &[target, drawn] : held) targets.push_back(target);
    return targets;
}

// The target held_targets named: several of other sizes or kinds may share its address, zeta, pitch and format. One
// no longer held as it was (resized since) reads the latest drawn of those that share them.
NVxx_renderer::gpu_surface *NVxx_renderer::held_target(const target_info &target) {
    gpu_surface *same = nullptr, *latest = nullptr;
    for (auto &[key, surface] : surfaces) {
        if (!surface.color || surface.color_offset != target.color_offset || surface.zeta_offset != target.zeta_offset ||
            surface.pitch != target.pitch || surface.format != target.format)
            continue;
        if (surface.type == target.type && surface.width == target.width && surface.height == target.height &&
            (surface.depth ? surface.depth->zeta_pitch : 0) == target.zeta_pitch)
            same = &surface;
        if (!latest || surface.drawn > latest->drawn) latest = &surface;
    }
    return same ? same : latest;
}

bool NVxx_renderer::read_target_rgba(const target_info &target, std::vector<u32> &destination) {
    finish_render();
    gpu_surface *read = held_target(target);
    if (!read) return false;
    destination.resize(static_cast<size_t>(read->width) * read->height);
    return read_surface_pixels(*read, destination.data());
}

bool NVxx_renderer::read_target_whole(const target_info &target, std::vector<u32> &destination, u32 &width, u32 &height) {
    finish_render();
    gpu_surface *read = held_target(target);
    if (!read) return false;
    width = scaled(read->width, read->sixths);
    height = scaled(read->height, read->sixths);
    destination.resize(static_cast<size_t>(width) * height);
    return read_image_rgba(read->color, read->color_layout, width, height, destination.data());
}

bool NVxx_renderer::read_latest_target(u32 color_offset, target_info &target, std::vector<u32> &destination) {
    finish_render();
    gpu_surface *latest = nullptr;
    for (auto &[key, surface] : surfaces)
        if (surface.color && surface.color_offset == color_offset && (!latest || surface.drawn > latest->drawn))
            latest = &surface;
    if (!latest) return false;
    target = {latest->color_offset, latest->zeta_offset, latest->pitch, latest->depth ? latest->depth->zeta_pitch : 0,
              latest->format, latest->type, latest->width, latest->height};
    destination.resize(static_cast<size_t>(latest->width) * latest->height);
    return read_surface_pixels(*latest, destination.data());
}

bool NVxx_renderer::seed_target(const target_info &target, const std::vector<u32> &pixels) {
    if (!initialized || pixels.size() < static_cast<size_t>(target.width) * target.height) return false;
    NVxx::graphics::surface_t state{};
    state.color_offset = target.color_offset;
    state.zeta_offset = target.zeta_offset;
    state.pitch = target.pitch;
    state.zeta_pitch = target.zeta_pitch;
    state.format = target.format;
    state.type = target.type;
    state.clip_w = target.width;
    state.clip_h = target.height;
    finish_render();
    gpu_surface *surface = get_surface(state);
    if (!surface || surface->width != target.width || surface->height != target.height) return false;
    if (!load_surface_rgba(*surface, pixels.data())) return false;
    surface->drawn = ++draw_serial;
    ++surface->other_writes;
    surface->channels = gpu_surface::every_channel;
    return true;
}

// The depth aspect copies out as a float a sample and the stencil aspect as a byte.
bool NVxx_renderer::read_depth_stencil(u32 zeta_offset, u32 zeta_pitch, std::vector<f32> &depth,
                                       std::vector<u8> &stencil, u32 &width, u32 &height) {
    finish_render();
    depth_target *found = nullptr;
    for (auto &[key, candidate] : depth_targets)
        if (candidate.image && candidate.zeta_offset == zeta_offset && candidate.zeta_pitch == zeta_pitch &&
            (!found || candidate.written > found->written))
            found = &candidate;
    if (!found) return false;
    const u32 image_w = scaled(found->width, found->sixths), image_h = scaled(found->height, found->sixths);
    const VkDeviceSize depth_bytes = static_cast<VkDeviceSize>(image_w) * image_h * 4, stencil_bytes = static_cast<VkDeviceSize>(image_w) * image_h;
    VkBuffer buffers[2]{};
    VmaAllocation allocations[2]{};
    VmaAllocationInfo infos[2]{};
    for (i32 i = 0; i < 2; ++i) {
        VkBufferCreateInfo create{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        create.size = i ? stencil_bytes : depth_bytes;
        create.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo host{};
        host.usage = VMA_MEMORY_USAGE_AUTO;
        host.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        if (vmaCreateBuffer(allocator, &create, &host, &buffers[i], &allocations[i], &infos[i]) != VK_SUCCESS) {
            if (i) vmaDestroyBuffer(allocator, buffers[0], allocations[0]);
            return false;
        }
    }
    const VkImageLayout was = found->layout;
    VkCommandBuffer command = begin_command();
    image_barrier(command, found->image, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, found->layout,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy copy{};
    copy.imageExtent = {image_w, image_h, 1};
    copy.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    vkCmdCopyImageToBuffer(command, found->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffers[0], 1, &copy);
    copy.imageSubresource = {VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1};
    vkCmdCopyImageToBuffer(command, found->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffers[1], 1, &copy);
    image_barrier(command, found->image, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, found->layout,
                  was == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : was);
    submit_and_wait(command);
    vmaInvalidateAllocation(allocator, allocations[0], 0, depth_bytes);
    vmaInvalidateAllocation(allocator, allocations[1], 0, stencil_bytes);
    width = found->width;
    height = found->height;
    depth.resize(static_cast<size_t>(width) * height);
    stencil.resize(static_cast<size_t>(width) * height);
    const auto *depths = static_cast<const f32 *>(infos[0].pMappedData);
    const auto *stencils = static_cast<const u8 *>(infos[1].pMappedData);
    for (u32 y = 0; y < height; ++y)
        for (u32 x = 0; x < width; ++x) {
            const size_t from = static_cast<size_t>(scaled(y, found->sixths)) * image_w + scaled(x, found->sixths);
            depth[static_cast<size_t>(y) * width + x] = depths[from];
            stencil[static_cast<size_t>(y) * width + x] = stencils[from];
        }
    vmaDestroyBuffer(allocator, buffers[0], allocations[0]);
    vmaDestroyBuffer(allocator, buffers[1], allocations[1]);
    return true;
}

bool NVxx_renderer::write_image_rgba(VkImage image, VkImageLayout &layout,
                                          u32 width, u32 height,
                                          const u32 *source, u32 layers) {
    if (!image || !source || !width || !height) return false;
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(width) * height * 4;
    VkBuffer buffer{};
    VmaAllocation allocation{};
    VmaAllocationInfo allocation_info{};
    VkBufferCreateInfo create{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    create.size = bytes;
    create.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VmaAllocationCreateInfo host{};
    host.usage = VMA_MEMORY_USAGE_AUTO;
    host.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                 VMA_ALLOCATION_CREATE_MAPPED_BIT;
    if (vmaCreateBuffer(allocator, &create, &host, &buffer, &allocation,
                        &allocation_info) != VK_SUCCESS)
        return false;
    std::memcpy(allocation_info.pMappedData, source, static_cast<size_t>(bytes));
    vmaFlushAllocation(allocator, allocation, 0, bytes);
    VkCommandBuffer command = begin_command();
    image_barrier(command, image, VK_IMAGE_ASPECT_COLOR_BIT, layout,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    std::array<VkBufferImageCopy, 2> copies{};
    for (u32 layer = 0; layer < std::min<u32>(layers, 2); ++layer) {
        copies[layer].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1};
        copies[layer].imageExtent = {width, height, 1};
    }
    vkCmdCopyBufferToImage(command, buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, std::min<u32>(layers, 2),
                           copies.data());
    image_barrier(command, image, VK_IMAGE_ASPECT_COLOR_BIT, layout,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    submit_transfer(command, buffer, allocation);
    return true;
}
#endif
