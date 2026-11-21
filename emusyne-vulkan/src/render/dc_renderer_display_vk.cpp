#include "render/dc_renderer_vk_internal.h"

#ifdef JSM_VULKAN
#include "render/vk_external_memory.h"
#ifdef __APPLE__
#include <vulkan/vulkan_metal.h>
#endif

namespace {
constexpr VkImageUsageFlags display_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
constexpr u32 pixels_w = 640, pixels_h = 480;
}

void dc_renderer::release_display_image(display_slot &slot) {
    vk_external_memory::close(slot.memory_fd);
    if (slot.shared_memory) {
        if (slot.image) vkDestroyImage(ctx->device, slot.image, nullptr);
        vkFreeMemory(ctx->device, slot.shared_memory, nullptr);
    } else if (slot.image) vmaDestroyImage(allocator, slot.image, static_cast<VmaAllocation>(slot.allocation));
    slot.image = VK_NULL_HANDLE;
    slot.allocation = nullptr;
    slot.memory_fd = -1;
    slot.shared_memory = VK_NULL_HANDLE;
    slot.texture = nullptr;
    slot.layout = VK_IMAGE_LAYOUT_UNDEFINED;
}

void dc_renderer::destroy_display(display_slot &slot) {
    release_display_image(slot);
    if (slot.pixels) vmaDestroyBuffer(allocator, slot.pixels, static_cast<VmaAllocation>(slot.pixels_allocation));
    slot = {};
}

bool dc_renderer::make_shared_display_image(display_slot &slot, const VkImageCreateInfo &create) {
    if (!ctx->external_memory_fd) return false;
    VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    external.handleTypes = vk_external_memory::handle_type();
    VkImageCreateInfo image = create;
    image.pNext = &external;
    VkImage made{};
    if (vkCreateImage(ctx->device, &image, nullptr, &made) != VK_SUCCESS) return false;
    VkMemoryRequirements needs{};
    vkGetImageMemoryRequirements(ctx->device, made, &needs);
    VkPhysicalDeviceMemoryProperties types{};
    vkGetPhysicalDeviceMemoryProperties(ctx->phys, &types);
    u32 type = types.memoryTypeCount;
    for (u32 n = 0; n < types.memoryTypeCount && type == types.memoryTypeCount; ++n)
        if (((needs.memoryTypeBits >> n) & 1) && (types.memoryTypes[n].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            type = n;
    VkExportMemoryAllocateInfo exported{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
    exported.handleTypes = vk_external_memory::handle_type();
    VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.pNext = &exported;
    dedicated.image = made;
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.pNext = &dedicated;
    allocate.allocationSize = needs.size;
    allocate.memoryTypeIndex = type;
    VkDeviceMemory memory{};
    i32 fd = -1;
    if (type == types.memoryTypeCount || vkAllocateMemory(ctx->device, &allocate, nullptr, &memory) != VK_SUCCESS) {
        vkDestroyImage(ctx->device, made, nullptr);
        return false;
    }
    if (vkBindImageMemory(ctx->device, made, memory, 0) != VK_SUCCESS || !vk_external_memory::get(ctx->device, memory, fd)) {
        vkDestroyImage(ctx->device, made, nullptr);
        vkFreeMemory(ctx->device, memory, nullptr);
        return false;
    }
    slot.image = made;
    slot.shared_memory = memory;
    slot.memory_fd = fd;
    slot.shared_size = needs.size;
    slot.shared_type = type;
    return true;
}

bool dc_renderer::make_display_image(display_slot &slot, u32 w, u32 h, bool share) {
    release_display_image(slot);
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = VK_FORMAT_B8G8R8A8_UNORM;
    image.extent = {w, h, 1};
    image.mipLevels = image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = display_usage;
#ifdef __APPLE__
    VkExportMetalObjectCreateInfoEXT export_texture{VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECT_CREATE_INFO_EXT};
    export_texture.exportObjectType = VK_EXPORT_METAL_OBJECT_TYPE_METAL_TEXTURE_BIT_EXT;
    share = share && ctx->metal_objects;
    if (share) image.pNext = &export_texture;
#else
    share = share && make_shared_display_image(slot, image);
#endif
    if (!slot.image) {
        VmaAllocationCreateInfo allocation{};
        allocation.usage = VMA_MEMORY_USAGE_AUTO;
        allocation.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        VmaAllocation made{};
        if (vmaCreateImage(allocator, &image, &allocation, &slot.image, &made, nullptr) != VK_SUCCESS) {
            slot.image = VK_NULL_HANDLE;
            return false;
        }
        slot.allocation = made;
    }
    slot.width = w;
    slot.height = h;
    slot.generation = ++display_generation;
#ifdef __APPLE__
    if (share) {
        const auto export_objects = reinterpret_cast<PFN_vkExportMetalObjectsEXT>(
            vkGetDeviceProcAddr(ctx->device, "vkExportMetalObjectsEXT"));
        VkExportMetalTextureInfoEXT texture{VK_STRUCTURE_TYPE_EXPORT_METAL_TEXTURE_INFO_EXT};
        texture.image = slot.image;
        texture.plane = VK_IMAGE_ASPECT_PLANE_0_BIT;
        VkExportMetalObjectsInfoEXT objects{VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECTS_INFO_EXT};
        objects.pNext = &texture;
        if (export_objects) export_objects(ctx->device, &objects);
        slot.texture = texture.mtlTexture;
        if (!slot.texture) std::fprintf(stderr, "[dc] the display image could not be shared\n");
    }
#endif
    return true;
}

dc_renderer::display_image dc_renderer::display_info(u32 slot) const {
    if (slot >= display_slots) return {};
    const display_slot &display = displays[slot];
    return {display.width, display.height, display.generation, display.texture, display.memory_fd, display.shared_size, display.shared_type, ctx->device_uuid,
            static_cast<const u32 *>(display.pixels_map)};
}

bool dc_renderer::make_small_image() {
    if (small_img) return true;
    VkImageCreateInfo image_info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image_info.imageType = VK_IMAGE_TYPE_2D;
    image_info.format = color_format;
    image_info.extent = {pixels_w, pixels_h, 1};
    image_info.mipLevels = image_info.arrayLayers = 1;
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    VmaAllocation allocation{};
    if (vmaCreateImage(allocator, &image_info, &aci, &small_img, &allocation, nullptr) != VK_SUCCESS) {
        small_img = VK_NULL_HANDLE;
        return false;
    }
    small_alloc = allocation;
    return true;
}

void dc_renderer::record_reduce(VkCommandBuffer cmd) {
    img_barrier(cmd, small_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageBlit down{};
    down.srcSubresource = down.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    down.srcOffsets[1] = {static_cast<i32>(width), static_cast<i32>(height), 1};
    down.dstOffsets[1] = {static_cast<i32>(pixels_w), static_cast<i32>(pixels_h), 1};
    vkCmdBlitImage(cmd, output_image(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, small_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   1, &down, VK_FILTER_LINEAR);
    img_barrier(cmd, small_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
}

void dc_renderer::record_guest_copy(VkCommandBuffer cmd, VkBuffer buffer) {
    VkImage src = output_image();
    const bool reduce = width != pixels_w || height != pixels_h;
    if (!src || (reduce && !make_small_image())) return;
    VkImageLayout &layout = resolve_img ? resolve_layout : color_layout;
    img_barrier(cmd, src, VK_IMAGE_ASPECT_COLOR_BIT, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                ALL_GFX | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    if (reduce) record_reduce(cmd);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {pixels_w, pixels_h, 1};
    vkCmdCopyImageToBuffer(cmd, reduce ? small_img : src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region);
    VkBufferMemoryBarrier host{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    host.srcQueueFamilyIndex = host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    host.buffer = buffer;
    host.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &host, 0,
                         nullptr);
    img_barrier(cmd, src, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
    layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}

bool dc_renderer::read_guest_rgba(u32 *out) {
    if (!initialized) return false;
    if (width == pixels_w && height == pixels_h) return read_rgba(out);
    wait_frame();
    VkImage src = output_image();
    if (!src || !make_small_image()) return false;
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(pixels_w) * pixels_h * 4;
    VkBufferCreateInfo buffer_info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer_info.size = bytes;
    buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer staging{};
    VmaAllocation staging_alloc{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(allocator, &buffer_info, &aci, &staging, &staging_alloc, &info) != VK_SUCCESS) return false;
    VkImageLayout &layout = resolve_img ? resolve_layout : color_layout;
    VkCommandBuffer cmd = begin_cmd();
    img_barrier(cmd, src, VK_IMAGE_ASPECT_COLOR_BIT, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                ALL_GFX | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    record_reduce(cmd);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {pixels_w, pixels_h, 1};
    vkCmdCopyImageToBuffer(cmd, small_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging, 1, &region);
    VkBufferMemoryBarrier host{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    host.srcQueueFamilyIndex = host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    host.buffer = staging;
    host.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &host, 0,
                         nullptr);
    img_barrier(cmd, src, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
    submit_wait(cmd);
    layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vmaInvalidateAllocation(allocator, staging_alloc, 0, bytes);
    std::memcpy(out, info.pMappedData, static_cast<size_t>(bytes));
    vmaDestroyBuffer(allocator, staging, staging_alloc);
    return true;
}

bool dc_renderer::present(u32 slot, bool share, std::function<void()> ready) {
    if (!initialized || slot >= display_slots) return false;
    wait_frame();
    display_slot &display = displays[slot];
    VkImage out = output_image();
    if (!out) return false;
    const u32 w = width, h = height;
    if ((!display.image || display.width != w || display.height != h || (share && ctx->metal_objects && !display.texture) ||
         (share && ctx->external_memory_fd && display.memory_fd < 0)) &&
        !make_display_image(display, w, h, share))
        return false;
    if (!display.pixels) {
        VkBufferCreateInfo buffer_info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        buffer_info.size = static_cast<VkDeviceSize>(pixels_w) * pixels_h * 4;
        buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo aci = {};
        aci.usage = VMA_MEMORY_USAGE_AUTO;
        aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocation allocation{};
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(allocator, &buffer_info, &aci, &display.pixels, &allocation, &info) != VK_SUCCESS) {
            display.pixels = VK_NULL_HANDLE;
            return false;
        }
        display.pixels_allocation = allocation;
        display.pixels_map = info.pMappedData;
    }
    const bool reduce = w != pixels_w || h != pixels_h;
    if (reduce && !make_small_image()) return false;
    VkImageLayout &out_layout = resolve_img ? resolve_layout : color_layout;
    VkCommandBuffer cmd = begin_cmd();
    img_barrier(cmd, out, VK_IMAGE_ASPECT_COLOR_BIT, out_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                ALL_GFX | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    img_barrier(cmd, display.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageBlit whole{};
    whole.srcSubresource = whole.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    whole.srcOffsets[1] = whole.dstOffsets[1] = {static_cast<i32>(w), static_cast<i32>(h), 1};
    vkCmdBlitImage(cmd, out, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, display.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &whole,
                   VK_FILTER_NEAREST);
    VkImage pixels_from = out;
    if (reduce) {
        record_reduce(cmd);
        pixels_from = small_img;
    }
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {pixels_w, pixels_h, 1};
    vkCmdCopyImageToBuffer(cmd, pixels_from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, display.pixels, 1, &region);
    VkBufferMemoryBarrier host{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    host.srcQueueFamilyIndex = host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    host.buffer = display.pixels;
    host.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &host, 0,
                         nullptr);
    img_barrier(cmd, out, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
    out_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    if (display.memory_fd >= 0) {
        VkImageMemoryBarrier release{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        release.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        release.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        release.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        release.srcQueueFamilyIndex = ctx->queue_family;
        release.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        release.image = display.image;
        release.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &release);
        display.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    } else {
        img_barrier(cmd, display.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        display.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    VmaAllocation pixels = static_cast<VmaAllocation>(display.pixels_allocation);
    submit_frame(cmd, [this, pixels, ready = std::move(ready)] {
        vmaInvalidateAllocation(allocator, pixels, 0, VK_WHOLE_SIZE);
        if (ready) ready();
    });
    return true;
}
#endif
