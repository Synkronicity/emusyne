#include "my_texture_vulkan.h"

#ifdef JSM_VULKAN
#include <cstdio>
#include <cstring>
#include "render/vk_context.h"
#include "vma/vk_mem_alloc.h"
#include "../vendor/myimgui/backends/imgui_impl_vulkan.h"

static void img_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to,
                        VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage,
                        VkAccessFlags src_access, VkAccessFlags dst_access) {
    VkImageMemoryBarrier b = {};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b.srcAccessMask = src_access; b.dstAccessMask = dst_access;
    vkCmdPipelineBarrier(cb, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

void my_texture::setup(vk_context *in_ctx, const char *label, u32 twidth, u32 theight) {
    ctx = in_ctx;
    if (!ctx) { printf("\nmy_texture(vk): null context for '%s'", label); is_good = 0; return; }
    width = twidth; height = theight;

    VkImageCreateInfo ii = {};
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent = {width, height, 1};
    ii.mipLevels = 1; ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VmaAllocationCreateInfo aci = {}; aci.usage = VMA_MEMORY_USAGE_AUTO;
    VmaAllocation alloc_h{};
    if (vmaCreateImage(ctx->allocator, &ii, &aci, &tex.image, &alloc_h, nullptr) != VK_SUCCESS) {
        printf("\nmy_texture(vk): image create failed (%s)", label); is_good = 0; return;
    }
    alloc = alloc_h;

    VkImageViewCreateInfo vi = {};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = tex.image; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = ii.format;
    vi.components.a = VK_COMPONENT_SWIZZLE_ONE;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCreateImageView(ctx->device, &vi, nullptr, &view);

    ds = ImGui_ImplVulkan_AddTexture(ctx->sampler_nearest, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    ds_linear = ImGui_ImplVulkan_AddTexture(ctx->sampler_linear, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    layout = VK_IMAGE_LAYOUT_UNDEFINED;
    snprintf(store_label, sizeof(store_label), "%s", label);
    is_good = 1;
}

ImTextureRef my_texture::for_image(bool nearest) { return reinterpret_cast<ImTextureID>(nearest ? ds : ds_linear); }

void my_texture::upload_data(void *source_ptr, size_t, u32 source_width, u32 source_height) {
    upload_region(source_ptr, source_width, source_width, source_height);
}

void my_texture::upload_region(void *source_ptr, u32 stride_px, u32 region_w, u32 region_h) {
    if (!is_good || !ctx) return;
    const u32 cw = region_w < width ? region_w : width;
    const u32 ch = region_h < height ? region_h : height;
    if (cw == 0 || ch == 0 || stride_px == 0) return;
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(stride_px) * ch * 4;

    VkBufferCreateInfo bi = {};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = bytes; bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VmaAllocationCreateInfo baci = {};
    baci.usage = VMA_MEMORY_USAGE_AUTO;
    baci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer staging{}; VmaAllocation salloc{}; VmaAllocationInfo sinfo{};
    if (vmaCreateBuffer(ctx->allocator, &bi, &baci, &staging, &salloc, &sinfo) != VK_SUCCESS) return;
    memcpy(sinfo.pMappedData, source_ptr, static_cast<size_t>(bytes));

    VkCommandBuffer cb = ctx->begin_oneshot();
    img_barrier(cb, tex.image, layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferImageCopy reg = {};
    reg.bufferRowLength = stride_px; reg.bufferImageHeight = ch;
    reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    reg.imageExtent = {cw, ch, 1};
    vkCmdCopyBufferToImage(cb, staging, tex.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
    img_barrier(cb, tex.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    ctx->end_oneshot(cb);
    layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    vmaDestroyBuffer(ctx->allocator, staging, salloc);
}

my_texture::~my_texture() {
    if (!ctx || ctx->device == VK_NULL_HANDLE) return;
    if (ds) ImGui_ImplVulkan_RemoveTexture(ds);
    if (ds_linear) ImGui_ImplVulkan_RemoveTexture(ds_linear);
    if (view) vkDestroyImageView(ctx->device, view, nullptr);
    if (tex.image) vmaDestroyImage(ctx->allocator, tex.image, static_cast<VmaAllocation>(alloc));
}
#endif
