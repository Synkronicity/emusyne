bool pc_glide_renderer::read_image_rgba(
    VkImage image, VkImageLayout &layout, u32 *destination) {
    if (!initialized || !destination) return false;
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(width) * height * sizeof(u32);
    VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer.size = bytes;
    buffer.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo allocation{};
    allocation.usage = VMA_MEMORY_USAGE_AUTO;
    allocation.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT |
                       VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer download{};
    VmaAllocation download_allocation{};
    VmaAllocationInfo download_info{};
    if (vmaCreateBuffer(allocator, &buffer, &allocation, &download,
                        &download_allocation, &download_info) != VK_SUCCESS)
        return false;

    VkCommandBuffer command = begin_command();
    image_barrier(command, image, VK_IMAGE_ASPECT_COLOR_BIT, layout,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                  VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferImageCopy copy{};
    copy.bufferRowLength = width;
    copy.bufferImageHeight = height;
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {width, height, 1};
    vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           download, 1, &copy);
    image_barrier(command, image, VK_IMAGE_ASPECT_COLOR_BIT,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                  VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
    submit_and_wait(command);
    layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vmaInvalidateAllocation(allocator, download_allocation, 0, bytes);
    std::memcpy(destination, download_info.pMappedData, static_cast<size_t>(bytes));
    vmaDestroyBuffer(allocator, download, download_allocation);
    return true;
}

bool pc_glide_renderer::read_rgba(u32 *destination) {
    return display_gamma_active
        ? read_image_rgba(display_image, display_layout, destination)
        : read_color_rgba(destination);
}

bool pc_glide_renderer::read_color_rgba(u32 *destination) {
    return read_image_rgba(color_image, color_layout, destination);
}

bool pc_glide_renderer::write_color_rgba(const u32 *source, f32 gamma) {
    if (!initialized || !source) return false;
    const VkDeviceSize bytes =
        static_cast<VkDeviceSize>(width) * height * sizeof(u32);
    VkBufferCreateInfo buffer_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer_info.size = bytes;
    buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VmaAllocationCreateInfo allocation_info{};
    allocation_info.usage = VMA_MEMORY_USAGE_AUTO;
    allocation_info.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                            VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer upload{};
    VmaAllocation upload_allocation{};
    VmaAllocationInfo mapped{};
    if (vmaCreateBuffer(allocator, &buffer_info, &allocation_info,
                        &upload, &upload_allocation, &mapped) != VK_SUCCESS)
        return false;
    std::memcpy(mapped.pMappedData, source, static_cast<size_t>(bytes));
    vmaFlushAllocation(allocator, upload_allocation, 0, bytes);

    VkMemoryBarrier from_host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    from_host.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
    from_host.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    VkCommandBuffer command = begin_command();
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_HOST_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &from_host,
                         0, nullptr, 0, nullptr);
    const bool initialize = color_layout == VK_IMAGE_LAYOUT_UNDEFINED;
    image_barrier(command, color_image, VK_IMAGE_ASPECT_COLOR_BIT, color_layout,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  initialize ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                             : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT,
                  initialize ? 0 : VK_ACCESS_SHADER_READ_BIT,
                  VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferImageCopy copy{};
    copy.bufferRowLength = width;
    copy.bufferImageHeight = height;
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {width, height, 1};
    vkCmdCopyBufferToImage(command, upload, color_image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    image_barrier(command, color_image, VK_IMAGE_ASPECT_COLOR_BIT,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_PIPELINE_STAGE_TRANSFER_BIT,
                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                  VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    color_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    record_display_gamma(command, gamma);
    submit_and_wait(command);
    vmaDestroyBuffer(allocator, upload, upload_allocation);
    return true;
}

