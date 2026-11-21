#include "render/dc_renderer_vk_internal.h"

#ifdef JSM_VULKAN
void dc_renderer::read_color_rect(u32 w, u32 h, u32 *out) {
    if (!initialized || !color_img || !w || !h) return;
    wait_frame();
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(w) * h * 4;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer dl{};
    VmaAllocation dalloc{};
    VmaAllocationInfo dinfo{};
    if (vmaCreateBuffer(allocator, &bi, &aci, &dl, &dalloc, &dinfo) != VK_SUCCESS) return;
    VkCommandBuffer cb = begin_cmd();
    img_barrier(cb, color_img, VK_IMAGE_ASPECT_COLOR_BIT, color_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                ALL_GFX, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferImageCopy reg = {};
    reg.bufferRowLength = w;
    reg.bufferImageHeight = h;
    reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    reg.imageOffset = {0, 0, 0};
    reg.imageExtent = {w, h, 1};
    vkCmdCopyImageToBuffer(cb, color_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dl, 1, &reg);
    VkBufferMemoryBarrier host_read{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    host_read.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host_read.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    host_read.srcQueueFamilyIndex = host_read.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    host_read.buffer = dl;
    host_read.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 0, nullptr, 1, &host_read, 0, nullptr);
    img_barrier(cb, color_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
    submit_wait(cb);
    color_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vmaInvalidateAllocation(allocator, dalloc, 0, bytes);
    memcpy(out, dinfo.pMappedData, static_cast<size_t>(bytes));
    vmaDestroyBuffer(allocator, dl, dalloc);
}

void dc_renderer::blit_scanout(const u32 *src, u32 fw, u32 fh) {
    if (!initialized) return;
    wait_frame();
    reconfigure();
    if (!src || fw == 0 || fh == 0) return;
    if (fw > 640) fw = 640;
    if (fh > 480) fh = 480;
    fb_pixels.resize(static_cast<size_t>(width) * height);
    for (u32 dy = 0; dy < height; dy++) {
        const u32 *srow = src + static_cast<size_t>(dy * fh / height) * 640;
        u32 *drow = fb_pixels.data() + static_cast<size_t>(dy) * width;
        for (u32 dx = 0; dx < width; dx++) drow[dx] = srow[dx * fw / width];
    }
    VkImage out = output_image();
    VkImageLayout &lay = resolve_img ? resolve_layout : color_layout;
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(width) * height * 4;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VmaAllocationCreateInfo baci = {};
    baci.usage = VMA_MEMORY_USAGE_AUTO;
    baci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer staging{};
    VmaAllocation salloc{};
    VmaAllocationInfo sinfo{};
    if (vmaCreateBuffer(allocator, &bi, &baci, &staging, &salloc, &sinfo) != VK_SUCCESS) return;
    memcpy(sinfo.pMappedData, fb_pixels.data(), static_cast<size_t>(bytes));
    vmaFlushAllocation(allocator, salloc, 0, bytes);
    VkCommandBuffer cb = begin_cmd();
    img_barrier(cb, out, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferImageCopy reg = {};
    reg.bufferRowLength = width;
    reg.bufferImageHeight = height;
    reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    reg.imageExtent = {width, height, 1};
    vkCmdCopyBufferToImage(cb, staging, out, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
    img_barrier(cb, out, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    submit_wait(cb);
    lay = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vmaDestroyBuffer(allocator, staging, salloc);
}

// When FB_X/Y_CLIP is a partial window, real HW leaves FB content outside the window untouched.
void dc_renderer::seed_target(const snapshot &s, const u32 *seed, u32 tw, u32 th) {
    const u32 fw = s.fb_w ? s.fb_w : 640, fh = s.fb_h ? s.fb_h : 480;
    fb_pixels.assign(static_cast<size_t>(tw) * th, 0);
    if (seed)
        for (u32 dy = 0; dy < th; dy++) {
            const u32 *srow = seed + static_cast<size_t>(dy * fh / th) * fw;
            u32 *drow = fb_pixels.data() + static_cast<size_t>(dy) * tw;
            for (u32 dx = 0; dx < tw; dx++) drow[dx] = srow[dx * fw / tw];
        }
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(tw) * th * 4;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VmaAllocationCreateInfo baci = {};
    baci.usage = VMA_MEMORY_USAGE_AUTO;
    baci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer staging{};
    VmaAllocation salloc{};
    VmaAllocationInfo sinfo{};
    if (vmaCreateBuffer(allocator, &bi, &baci, &staging, &salloc, &sinfo) != VK_SUCCESS) return;
    memcpy(sinfo.pMappedData, fb_pixels.data(), static_cast<size_t>(bytes));
    vmaFlushAllocation(allocator, salloc, 0, bytes);
    VkCommandBuffer cb = begin_cmd();
    img_barrier(cb, color_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferImageCopy reg = {};
    reg.bufferRowLength = tw;
    reg.bufferImageHeight = th;
    reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    reg.imageExtent = {tw, th, 1};
    vkCmdCopyBufferToImage(cb, staging, color_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
    submit_wait(cb);
    color_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    vmaDestroyBuffer(allocator, staging, salloc);
}

bool dc_renderer::read_rgba(u32 *out) {
    if (!initialized) return false;
    wait_frame();
    VkImage src = output_image();
    VkImageLayout &lay = resolve_img ? resolve_layout : color_layout;
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(width) * height * 4;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer dl{};
    VmaAllocation dalloc{};
    VmaAllocationInfo dinfo{};
    if (vmaCreateBuffer(allocator, &bi, &aci, &dl, &dalloc, &dinfo) != VK_SUCCESS) return false;
    VkCommandBuffer cb = begin_cmd();
    img_barrier(cb, src, VK_IMAGE_ASPECT_COLOR_BIT, lay, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                ALL_GFX, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferImageCopy reg = {};
    reg.bufferRowLength = width;
    reg.bufferImageHeight = height;
    reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    reg.imageExtent = {width, height, 1};
    vkCmdCopyImageToBuffer(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dl, 1, &reg);
    VkBufferMemoryBarrier host_read{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    host_read.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host_read.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    host_read.srcQueueFamilyIndex = host_read.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    host_read.buffer = dl;
    host_read.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 0, nullptr, 1, &host_read, 0, nullptr);
    img_barrier(cb, src, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
    submit_wait(cb);
    lay = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vmaInvalidateAllocation(allocator, dalloc, 0, bytes);
    memcpy(out, dinfo.pMappedData, static_cast<size_t>(bytes));
    vmaDestroyBuffer(allocator, dl, dalloc);
    return true;
}


#endif
