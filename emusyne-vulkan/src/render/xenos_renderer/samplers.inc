bool xenos_renderer::filterable(VkFormat format) {
    if (format == TARGET_FORMAT) return true;
    if (const auto found = filterable_formats.find(format); found != filterable_formats.end()) return found->second;
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(vk->phys, format, &fp);
    return filterable_formats[format] = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
}

VkFormat xenos_renderer::sixteen_words(const u32 *fetch) {
    const u32 words = X::texture_sixteen_words(fetch);
    const VkFormat as = words == 2 ? VK_FORMAT_R16G16B16A16_SNORM : VK_FORMAT_R16G16B16A16_UNORM;
    return words && filterable(as) ? as : VK_FORMAT_UNDEFINED;
}

bool xenos_renderer::float_filterable() {
    if (float_filter < 0) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(vk->phys, VK_FORMAT_R32_SFLOAT, &fp);
        float_filter = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? 1 : 0;
    }
    return float_filter == 1;
}

VkFormat xenos_renderer::as16_format() {
    if (as16_filter < 0) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(vk->phys, VK_FORMAT_R16G16B16A16_UNORM, &fp);
        as16_filter = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? 1 : 0;
        if (!as16_filter)
            report_unmodelled("xenos renderer", "\"as 16:16:16:16\" textures as 16-bit float: the device cannot filter 16-bit unsigned normalised");
    }
    return as16_filter ? VK_FORMAT_R16G16B16A16_UNORM : VK_FORMAT_R16G16B16A16_SFLOAT;
}

VkSampler xenos_renderer::sampler(const u32 *fetch, bool nearest_only) {
    // Clamps (dword 0, bits 10-12 x, 13-15 y) and filters (dword 3, bits 19-20 magnification,
    // 21-22 minification): the capture refused the rest. `nearest_only`: a format the device
    // cannot filter (32-bit float on some), sampled nearest (reported).
    // The mip filter (dword 3 bits 23-24: 0 point, 1 linear) and the anisotropy (bits 25-27: 0
    // off, 1-5 up to 1, 2, 4, 8, 16 to 1; Xenia's AnisoFilter) too: a texture's levels are its
    // image view's, which clamps the level of detail to them (one where it has its base alone).
    u32 key = ((fetch[0] >> 10) & 0x3f) | (((fetch[3] >> 19) & 0xf) << 6) | (((fetch[3] >> 23) & 1) << 10) |
              (std::min<u32>((fetch[3] >> 25) & 7, 5) << 11);
    // A border clamp's colour (dword 5 bits 0-1: 0 black, 1 white, 2 and 3 the YUV blacks, taken as
    // black), keyed only where a border is sampled.
    const bool border = ((fetch[0] >> 10) & 7) >= 6 || ((fetch[0] >> 13) & 7) >= 6;
    if (border) key |= ((fetch[5] & 3) == 1 ? 1u : 0u) << 14 | 1u << 15;
    // The constant's mip range (dword 4: the finest level allowed bits 2-5, the coarsest 6-9): the LOD
    // clamped to it.
    key |= ((fetch[4] >> 2) & 0xffu) << 16;
    if (nearest_only && ((key >> 6) & 0x1f)) {
        report_unmodelled("xenos renderer", "a 32-bit float texture filtered linearly where the device cannot: sampled nearest");
        key &= ~(0x1fu << 6);
    }
    auto &recent = samplers_recent[(key ^ key >> 8 ^ key >> 16) & (samplers_recent.size() - 1)];
    if (recent.second && recent.first == key) return recent.second;
    if (const auto found = samplers.find(key); found != samplers.end()) return recent = {key, found->second}, found->second;
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = ((key >> 6) & 3) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.minFilter = ((key >> 8) & 3) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = ((key >> 10) & 1) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = address_mode((fetch[0] >> 10) & 7);
    si.addressModeV = address_mode((fetch[0] >> 13) & 7);
    si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.borderColor = (key >> 14) & 1 ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    si.minLod = static_cast<float>((key >> 16) & 0xf);
    si.maxLod = static_cast<float>(std::max((key >> 16) & 0xf, (key >> 20) & 0xf));
    if (const u32 aniso = (key >> 11) & 7; aniso > 1 && vk->sampler_anisotropy && si.minFilter == VK_FILTER_LINEAR) {
        si.anisotropyEnable = VK_TRUE;
        si.maxAnisotropy = std::min(static_cast<float>(1u << (aniso - 1)), vk->props.limits.maxSamplerAnisotropy);
    }
    VkSampler s{};
    vkCreateSampler(device, &si, nullptr, &s);
    return samplers[key] = s;
}
