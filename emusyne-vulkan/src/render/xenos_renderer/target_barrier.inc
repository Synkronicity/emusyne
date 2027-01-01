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
