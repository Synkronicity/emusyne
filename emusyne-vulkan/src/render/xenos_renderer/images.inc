bool xenos_renderer::storable(VkFormat format, u32 &image_format) {
    switch (format) {
        case TARGET_FORMAT: image_format = 0; break;
        case VK_FORMAT_R32_SFLOAT: image_format = 1; break;
        case VK_FORMAT_R32G32_SFLOAT: image_format = 2; break;
        case VK_FORMAT_R32G32B32A32_SFLOAT: image_format = 3; break;
        case VK_FORMAT_R16G16_SFLOAT: image_format = 4; break;
        case VK_FORMAT_R16G16B16A16_SFLOAT: image_format = 5; break;
        case VK_FORMAT_R16G16B16A16_UNORM: image_format = 6; break;
        case PACKED10_FORMAT: image_format = 7; break;
        case VK_FORMAT_R16G16B16A16_SNORM: image_format = 8; break;
        default: return false;
    }
    static std::map<VkFormat, bool> known;
    const auto [it, fresh] = known.try_emplace(format, false);
    if (fresh) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(vk->phys, format, &fp);
        it->second = fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
    }
    return it->second;
}

// The format of whole numbers that has a float format's bits, or none.
static VkFormat words_format(VkFormat f) {
    return f == VK_FORMAT_R32_SFLOAT || f == VK_FORMAT_R16G16_SFLOAT ? VK_FORMAT_R32_UINT
           : f == VK_FORMAT_R32G32_SFLOAT || f == VK_FORMAT_R16G16B16A16_SFLOAT ? VK_FORMAT_R32G32_UINT : VK_FORMAT_UNDEFINED;
}
bool xenos_renderer::make_image(u32 width, u32 height, VkFormat format, VkSampleCountFlagBits samples, VkImageUsageFlags usage,
                                image &out, u32 levels) {
    if (const auto pool = image_pool.find({width, height, format, samples, usage, levels}); pool != image_pool.end() && !pool->second.empty()) {
        out = pool->second.back();
        pool->second.pop_back();
        pooled_bytes -= out.bytes();
        ++images_reused;
        if (poison_of()) poison(out, levels);
        return true;
    }
    ++images_made;
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = format;
    ii.extent = {width, height, 1};
    ii.mipLevels = levels;
    ii.arrayLayers = 1;
    ii.samples = samples;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage | (poison_of() ? VkImageUsageFlags{VK_IMAGE_USAGE_TRANSFER_DST_BIT} : 0);
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    // A 2x depth target drawn with Xenos's sample positions (xenos_2x_places), which its
    // layout changes pass along (target_barrier).
    if (vk->sample_locations_2x && samples == VK_SAMPLE_COUNT_2_BIT && (usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))
        ii.flags |= VK_IMAGE_CREATE_SAMPLE_LOCATIONS_COMPATIBLE_DEPTH_BIT_EXT;
    // A decoded texture of floats is seen as whole numbers too (cached_decode::words).
    const VkFormat seen_as[2] = {format, words_format(format)};
    VkImageFormatListCreateInfo list{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    if (seen_as[1] != VK_FORMAT_UNDEFINED && (usage & VK_IMAGE_USAGE_STORAGE_BIT) && (usage & VK_IMAGE_USAGE_SAMPLED_BIT))
        list.viewFormatCount = 2, list.pViewFormats = seen_as, ii.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, ii.pNext = &list;
    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    if (sampled_memory && !(usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))) aci.pool = sampled_memory;
    VkResult r = vmaCreateImage(vk->allocator, &ii, &aci, &out.handle, &out.allocation, nullptr);
    if (r != VK_SUCCESS && aci.pool) { // (larger than a block, or of a type it has not)
        aci.pool = VK_NULL_HANDLE;
        r = vmaCreateImage(vk->allocator, &ii, &aci, &out.handle, &out.allocation, nullptr);
    }
    if (r != VK_SUCCESS) {
        char what[128];
        std::snprintf(what, sizeof what, "an image of %ux%u, format %d, %d samples, %u levels (usage %x)", width, height, static_cast<int>(format), static_cast<int>(samples), levels, usage);
        if (!make_room(what, r)) return false;
        r = vmaCreateImage(vk->allocator, &ii, &aci, &out.handle, &out.allocation, nullptr);
        if (r != VK_SUCCESS) return out = {}, false;
    }
    out.width = width;
    out.height = height;
    out.format = format;
    out.samples = samples;
    out.usage = usage;
    out.levels = levels;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = out.handle;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = {format != depth_format ? VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT}
                                                  : VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT},
                           0, levels, 0, 1};
    if (vkCreateImageView(device, &vi, nullptr, &out.view) != VK_SUCCESS) return false;
    if (usage & VK_IMAGE_USAGE_SAMPLED_BIT) viewed_images[out.view] = {vi};
    if (poison_of()) poison(out, levels);
    return true;
}

void xenos_renderer::destroy_view(VkImageView view) {
    if (const auto found = viewed_images.find(view); found != viewed_images.end()) {
        for (const auto &[order, v] : found->second.ordered) vkDestroyImageView(device, v, nullptr);
        if (!found->second.ordered.empty()) ordered_recent.fill({});
        viewed_images.erase(found);
    }
    vkDestroyImageView(device, view, nullptr);
}

VkImageView xenos_renderer::ordered_view(VkImageView view, u32 order) {
    if (order == ORDER_IDENTITY) return view;
    auto &recent = ordered_recent[(reinterpret_cast<u64>(view) >> 4 ^ reinterpret_cast<u64>(view) >> 12 ^ order) & (ordered_recent.size() - 1)];
    if (recent.of == view && recent.order == order) return recent.view;
    const auto found = viewed_images.find(view);
    if (found == viewed_images.end()) {
        report_unmodelled("xenos renderer", "a texture's view not known where its swizzle is needed: its own components");
        return view;
    }
    viewed &v = found->second;
    const auto have = std::ranges::find_if(v.ordered, [&](const auto &o) { return o.first == order; });
    VkImageView made = have != v.ordered.end() ? have->second : VK_NULL_HANDLE;
    if (!made) {
        VkImageViewCreateInfo vi = v.create;
        const VkComponentSwizzle own[4] = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A};
        const VkComponentSwizzle given[4] = {v.create.components.r, v.create.components.g, v.create.components.b, v.create.components.a};
        VkComponentSwizzle to[4];
        for (u32 i = 0; i < 4; ++i) {
            const u32 sel = (order >> (3 * i)) & 7;
            to[i] = sel > 3 ? (sel == 5 ? VK_COMPONENT_SWIZZLE_ONE : VK_COMPONENT_SWIZZLE_ZERO) : given[sel] == VK_COMPONENT_SWIZZLE_IDENTITY ? own[sel] : given[sel];
        }
        vi.components = {to[0], to[1], to[2], to[3]};
        if (vkCreateImageView(device, &vi, nullptr, &made) != VK_SUCCESS) {
            report_unmodelled("xenos renderer", "a texture's view in its swizzle's order could not be made: its own components");
            return view;
        }
        v.ordered.emplace_back(order, made);
    }
    recent = {view, made, order};
    return made;
}

void xenos_renderer::free_made(batch_resources &made) {
    for (VkImageView v : made.views) destroy_view(v);
    for (VkFramebuffer f : made.framebuffers) vkDestroyFramebuffer(device, f, nullptr);
    for (auto &b : made.buffers) free_buffer(b);
    free_slices(made);
    for (auto &i : made.images) free_image(i);
    made.views.clear();
    made.framebuffers.clear();
    made.buffers.clear();
    made.images.clear();
}

void xenos_renderer::free_image(image &i) {
    if (!i.handle) return;
    const size_t bytes = i.bytes();
    static const bool pool_mips = !(test_env("XBOX360_POOL_MIPS") && test_env("XBOX360_POOL_MIPS")[0] == '0'); // =0 (a test switch): none with mip levels
    if (i.view && i.width && (i.levels == 1 || pool_mips) && pool_room(bytes)) {
        pooled_bytes += bytes;
        i.pooled_at = ++pool_clock, i.pooled_in = batch_number;
        image_pool[{i.width, i.height, i.format, i.samples, i.usage, i.levels}].push_back(i);
    } else {
        if (i.view) destroy_view(i.view);
        vmaDestroyImage(vk->allocator, i.handle, i.allocation);
    }
    i = {};
}
