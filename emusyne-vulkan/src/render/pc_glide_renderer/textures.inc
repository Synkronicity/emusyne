
pc_glide_renderer::gpu_texture *pc_glide_renderer::get_texture(
    const std::shared_ptr<const PC::glide_texture> &source) {
#ifdef PC_GLIDE_TEXTURE_PROFILE
    glide_tex_profile.texture_lookups++;
#endif
    const auto host = source && !source->rgba.empty() ? source : white_texture;
    if (!host) return nullptr;
    if (!host->width || !host->height ||
        host->rgba.size() != static_cast<size_t>(host->width) * host->height)
        return nullptr;

    std::vector<const std::vector<u32> *> mip_pixels;
    // Vulkan/Metal validate mipLevels against the extent: floor(log2(max dimension)) + 1.
    const u32 max_mip_levels =
        32u - static_cast<u32>(__builtin_clz(std::max(host->width, host->height)));
    if (
        host->levels[0].width && !host->rgba.empty()
    ) {
        for (u32 index = 0; index < host->levels.size() && index < max_mip_levels; index++) {
            const auto &level = host->levels[index];
            const u32 level_width = std::max(1u, host->width >> index);
            const u32 level_height = std::max(1u, host->height >> index);
            if (level.width != level_width || level.height != level_height ||
                (index == 0 ? host->rgba.size() : level.rgba.size()) !=
                    static_cast<size_t>(level_width) * level_height)
                break;
            mip_pixels.push_back(index == 0 ? &host->rgba : &level.rgba);
        }
    }
    if (mip_pixels.empty())
        mip_pixels.push_back(&host->rgba);
    const u32 mip_levels = static_cast<u32>(mip_pixels.size());
    const texture_key key{
        host->content_hash, host->width, host->height, mip_levels};
    auto found = textures.find(key);
    if (found != textures.end()) {
#ifdef PC_GLIDE_TEXTURE_PROFILE
        glide_tex_profile.texture_hits++;
#endif
        found->second.last_used_sequence = rendering_sequence;
        return &found->second;
    }
#ifdef PC_GLIDE_TEXTURE_PROFILE
    glide_tex_profile.texture_misses++;
#endif

    gpu_texture texture{};
    texture.last_used_sequence = rendering_sequence;
    texture.width = host->width;
    texture.height = host->height;
    texture.mip_levels = mip_levels;
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = VK_FORMAT_R8G8B8A8_UNORM;
    image.extent = {host->width, host->height, 1};
    image.mipLevels = mip_levels;
    image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo allocation{};
    allocation.usage = VMA_MEMORY_USAGE_AUTO;
    VmaAllocation image_allocation{};
    if (vmaCreateImage(allocator, &image, &allocation, &texture.image, &image_allocation,
                       nullptr) != VK_SUCCESS)
        return nullptr;
    texture.allocation = image_allocation;
    texture.view = make_view(texture.image, image.format, VK_IMAGE_ASPECT_COLOR_BIT,
                             false, mip_levels);

    VkDeviceSize bytes = 0;
    for (const auto *pixels : mip_pixels)
        bytes += pixels->size() * sizeof(u32);
#ifdef PC_GLIDE_TEXTURE_PROFILE
    glide_tex_profile.upload_bytes += bytes;
#endif
    VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer.size = bytes;
    buffer.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VmaAllocationCreateInfo staging_allocation{};
    staging_allocation.usage = VMA_MEMORY_USAGE_AUTO;
    staging_allocation.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                               VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer staging{};
    VmaAllocation staging_handle{};
    VmaAllocationInfo staging_info{};
    if (vmaCreateBuffer(allocator, &buffer, &staging_allocation, &staging, &staging_handle,
                        &staging_info) != VK_SUCCESS) {
        destroy_texture(texture);
        return nullptr;
    }
    auto *destination = static_cast<u8 *>(staging_info.pMappedData);
    VkDeviceSize destination_offset = 0;
    std::vector<VkBufferImageCopy> copies;
    copies.reserve(mip_levels);
    for (u32 index = 0; index < mip_levels; index++) {
        const auto &pixels = *mip_pixels[index];
        const VkDeviceSize level_bytes = pixels.size() * sizeof(u32);
        std::memcpy(destination + destination_offset, pixels.data(),
                    static_cast<size_t>(level_bytes));
        VkBufferImageCopy copy{};
        copy.bufferOffset = destination_offset;
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, index, 0, 1};
        copy.imageExtent = {
            std::max(1u, host->width >> index),
            std::max(1u, host->height >> index), 1};
        copies.push_back(copy);
        destination_offset += level_bytes;
    }
    VkCommandBuffer command = begin_command();
    image_barrier(command, texture.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                  mip_levels);
    vkCmdCopyBufferToImage(command, staging, texture.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           mip_levels, copies.data());
    image_barrier(command, texture.image, VK_IMAGE_ASPECT_COLOR_BIT,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                  VK_ACCESS_SHADER_READ_BIT, mip_levels);
    submit_and_wait(command);
    vmaDestroyBuffer(allocator, staging, staging_handle);

    auto [inserted, created] = textures.emplace(key, std::move(texture));
    return created ? &inserted->second : nullptr;
}

VkSampler pc_glide_renderer::get_sampler(
    const PC::glide_texture &texture, const PC::glide_render_state &state) {
    const u64 key = texture_sampling_key(texture, state);
    if (auto found = samplers.find(key); found != samplers.end()) {
#ifdef PC_GLIDE_TEXTURE_PROFILE
        glide_tex_profile.sampler_hits++;
#endif
        return found->second;
#ifdef PC_GLIDE_TEXTURE_PROFILE
    } else {
        glide_tex_profile.sampler_misses++;
#endif
    }

    VkSamplerCreateInfo create{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    create.minFilter = state.texture_min_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    create.magFilter = state.texture_mag_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    create.mipmapMode = state.texture_lod_blend ? VK_SAMPLER_MIPMAP_MODE_LINEAR
                                          : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    create.addressModeU = state.texture_clamp_s ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE
                                          : VK_SAMPLER_ADDRESS_MODE_REPEAT;
    create.addressModeV = state.texture_clamp_t ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE
                                          : VK_SAMPLER_ADDRESS_MODE_REPEAT;
    create.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    create.minLod = 0.0f;
    create.maxLod =
        state.texture_mipmap_mode ? 1000.0f : 0.0f;
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(ctx->phys, &properties);
    create.mipLodBias = std::clamp(
        state.texture_lod_bias, -properties.limits.maxSamplerLodBias,
        properties.limits.maxSamplerLodBias);
    VkSampler sampler{};
    if (vkCreateSampler(ctx->device, &create, nullptr, &sampler) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    samplers.emplace(key, sampler);
    return sampler;
}

VkDescriptorSet pc_glide_renderer::get_descriptor(
    gpu_texture &texture, const PC::glide_texture &sampling,
    const PC::glide_render_state &state) {
    const u64 key = texture_sampling_key(sampling, state);
    if (auto found = texture.descriptors.find(key);
        found != texture.descriptors.end()) {
#ifdef PC_GLIDE_TEXTURE_PROFILE
        glide_tex_profile.descriptor_hits++;
#endif
        return found->second;
#ifdef PC_GLIDE_TEXTURE_PROFILE
    } else {
        glide_tex_profile.descriptor_misses++;
#endif
    }
    const VkSampler sampler = get_sampler(sampling, state);
    if (!sampler) return VK_NULL_HANDLE;

    VkDescriptorSetAllocateInfo allocation{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocation.descriptorPool = descriptor_pool;
    allocation.descriptorSetCount = 1;
    allocation.pSetLayouts = &texture_layout;
    VkDescriptorSet descriptor{};
    if (vkAllocateDescriptorSets(ctx->device, &allocation, &descriptor) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    VkDescriptorImageInfo image{
        sampler, texture.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = descriptor;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &image;
    vkUpdateDescriptorSets(ctx->device, 1, &write, 0, nullptr);
    texture.descriptors.emplace(key, descriptor);
    return descriptor;
}

void pc_glide_renderer::destroy_texture(gpu_texture &texture) {
    if (descriptor_pool)
        for (auto &[key, descriptor] : texture.descriptors)
            vkFreeDescriptorSets(ctx->device, descriptor_pool, 1, &descriptor);
    if (texture.view) vkDestroyImageView(ctx->device, texture.view, nullptr);
    if (texture.image)
        vmaDestroyImage(allocator, texture.image,
                        static_cast<VmaAllocation>(texture.allocation));
    texture = {};
}

VkImageView pc_glide_renderer::inspect_texture(
    const std::shared_ptr<const PC::glide_texture> &texture) {
    gpu_texture *gpu = get_texture(texture);
    return gpu ? gpu->view : VK_NULL_HANDLE;
}

