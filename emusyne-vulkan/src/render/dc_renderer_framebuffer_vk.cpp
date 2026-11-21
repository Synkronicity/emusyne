#include "render/dc_renderer_vk_internal.h"

#ifdef JSM_VULKAN
void dc_renderer::read_color_rect(u32 w, u32 h, u32 *out) {
    if (!initialized || !color_img || !w || !h) return;
    wait_frame();
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(w) * h * 4;
    VkBufferCreateInfo buffer_info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer_info.size = bytes;
    buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer download{};
    VmaAllocation download_alloc{};
    VmaAllocationInfo download_info{};
    if (vmaCreateBuffer(allocator, &buffer_info, &aci, &download, &download_alloc, &download_info) != VK_SUCCESS) return;
    VkCommandBuffer cmd = begin_cmd();
    img_barrier(cmd, color_img, VK_IMAGE_ASPECT_COLOR_BIT, color_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                ALL_GFX, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferImageCopy region = {};
    region.bufferRowLength = w;
    region.bufferImageHeight = h;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageOffset = {0, 0, 0};
    region.imageExtent = {w, h, 1};
    vkCmdCopyImageToBuffer(cmd, color_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, download, 1, &region);
    VkBufferMemoryBarrier host_read{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    host_read.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host_read.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    host_read.srcQueueFamilyIndex = host_read.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    host_read.buffer = download;
    host_read.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 0, nullptr, 1, &host_read, 0, nullptr);
    img_barrier(cmd, color_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
    submit_wait(cmd);
    color_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vmaInvalidateAllocation(allocator, download_alloc, 0, bytes);
    memcpy(out, download_info.pMappedData, static_cast<size_t>(bytes));
    vmaDestroyBuffer(allocator, download, download_alloc);
}

void dc_renderer::blit_scanout(const u32 *src, u32 src_w, u32 src_h) {
    if (!initialized) return;
    wait_frame();
    reconfigure();
    if (!src || src_w == 0 || src_h == 0) return;
    if (src_w > 640) src_w = 640;
    if (src_h > 480) src_h = 480;
    fb_pixels.resize(static_cast<size_t>(width) * height);
    for (u32 dy = 0; dy < height; dy++) {
        const u32 *src_row = src + static_cast<size_t>(dy * src_h / height) * 640;
        u32 *dst_row = fb_pixels.data() + static_cast<size_t>(dy) * width;
        for (u32 dx = 0; dx < width; dx++) dst_row[dx] = src_row[dx * src_w / width];
    }
    VkImage out = output_image();
    VkImageLayout &layout = resolve_img ? resolve_layout : color_layout;
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(width) * height * 4;
    VkBufferCreateInfo buffer_info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer_info.size = bytes;
    buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VmaAllocationCreateInfo baci = {};
    baci.usage = VMA_MEMORY_USAGE_AUTO;
    baci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer staging{};
    VmaAllocation staging_alloc{};
    VmaAllocationInfo staging_info{};
    if (vmaCreateBuffer(allocator, &buffer_info, &baci, &staging, &staging_alloc, &staging_info) != VK_SUCCESS) return;
    memcpy(staging_info.pMappedData, fb_pixels.data(), static_cast<size_t>(bytes));
    vmaFlushAllocation(allocator, staging_alloc, 0, bytes);
    VkCommandBuffer cmd = begin_cmd();
    img_barrier(cmd, out, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferImageCopy region = {};
    region.bufferRowLength = width;
    region.bufferImageHeight = height;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {width, height, 1};
    vkCmdCopyBufferToImage(cmd, staging, out, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    img_barrier(cmd, out, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    submit_wait(cmd);
    layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vmaDestroyBuffer(allocator, staging, staging_alloc);
}

// When FB_X/Y_CLIP is a partial window, real HW leaves FB content outside the window untouched.
void dc_renderer::seed_target(const snapshot &pass, const u32 *seed, u32 target_w, u32 target_h) {
    const u32 source_w = pass.fb_w ? pass.fb_w : 640, source_h = pass.fb_h ? pass.fb_h : 480;
    fb_pixels.assign(static_cast<size_t>(target_w) * target_h, 0);
    if (seed)
        for (u32 dy = 0; dy < target_h; dy++) {
            const u32 *src_row = seed + static_cast<size_t>(dy * source_h / target_h) * source_w;
            u32 *dst_row = fb_pixels.data() + static_cast<size_t>(dy) * target_w;
            for (u32 dx = 0; dx < target_w; dx++) dst_row[dx] = src_row[dx * source_w / target_w];
        }
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(target_w) * target_h * 4;
    VkBufferCreateInfo buffer_info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer_info.size = bytes;
    buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VmaAllocationCreateInfo baci = {};
    baci.usage = VMA_MEMORY_USAGE_AUTO;
    baci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer staging{};
    VmaAllocation staging_alloc{};
    VmaAllocationInfo staging_info{};
    if (vmaCreateBuffer(allocator, &buffer_info, &baci, &staging, &staging_alloc, &staging_info) != VK_SUCCESS) return;
    memcpy(staging_info.pMappedData, fb_pixels.data(), static_cast<size_t>(bytes));
    vmaFlushAllocation(allocator, staging_alloc, 0, bytes);
    VkCommandBuffer cmd = begin_cmd();
    img_barrier(cmd, color_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferImageCopy region = {};
    region.bufferRowLength = target_w;
    region.bufferImageHeight = target_h;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {target_w, target_h, 1};
    vkCmdCopyBufferToImage(cmd, staging, color_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    submit_wait(cmd);
    color_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    vmaDestroyBuffer(allocator, staging, staging_alloc);
}

bool dc_renderer::read_rgba(u32 *out) {
    if (!initialized) return false;
    wait_frame();
    VkImage src = output_image();
    VkImageLayout &layout = resolve_img ? resolve_layout : color_layout;
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(width) * height * 4;
    VkBufferCreateInfo buffer_info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer_info.size = bytes;
    buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer download{};
    VmaAllocation download_alloc{};
    VmaAllocationInfo download_info{};
    if (vmaCreateBuffer(allocator, &buffer_info, &aci, &download, &download_alloc, &download_info) != VK_SUCCESS) return false;
    VkCommandBuffer cmd = begin_cmd();
    img_barrier(cmd, src, VK_IMAGE_ASPECT_COLOR_BIT, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                ALL_GFX, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferImageCopy region = {};
    region.bufferRowLength = width;
    region.bufferImageHeight = height;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {width, height, 1};
    vkCmdCopyImageToBuffer(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, download, 1, &region);
    VkBufferMemoryBarrier host_read{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    host_read.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host_read.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    host_read.srcQueueFamilyIndex = host_read.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    host_read.buffer = download;
    host_read.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 0, nullptr, 1, &host_read, 0, nullptr);
    img_barrier(cmd, src, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
    submit_wait(cmd);
    layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vmaInvalidateAllocation(allocator, download_alloc, 0, bytes);
    memcpy(out, download_info.pMappedData, static_cast<size_t>(bytes));
    vmaDestroyBuffer(allocator, download, download_alloc);
    return true;
}


#endif
