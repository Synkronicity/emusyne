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
