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
