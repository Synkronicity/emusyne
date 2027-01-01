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

void xenos_renderer::trim_textures() {
    // Between batches: those unused for TEXTURE_IDLE batches, then the least recently used while
    // over the limit; never one a batch in flight may read.
    if (batch_number % 64 == 0)
        for (auto it = texture_cache.begin(); it != texture_cache.end();) {
            if (it->second.used + TEXTURE_IDLE + in_flight_most < batch_number) {
                texture_cache_bytes -= it->second.bytes;
                free_image(it->second.img);
                it = texture_cache.erase(it);
            } else {
                ++it;
            }
        }
    while (texture_cache_bytes > TEXTURE_CACHE_LIMIT) {
        auto oldest = texture_cache.begin();
        for (auto it = texture_cache.begin(); it != texture_cache.end(); ++it)
            if (it->second.used < oldest->second.used) oldest = it;
        if (oldest == texture_cache.end() || oldest->second.used + in_flight_most >= batch_number) break;
        texture_cache_bytes -= oldest->second.bytes;
        free_image(oldest->second.img);
        texture_cache.erase(oldest);
    }
}

VkImageView xenos_renderer::picture_view(VkImage img, VkFormat format, bool swap, bool reverse) {
    std::array<VkComponentSwizzle, 4> c = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A};
    if (swap) std::swap(c[0], c[2]);
    if (reverse) std::reverse(c.begin(), c.end());
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.components = {c[0], c[1], c[2], c[3]};
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView v{};
    if (vkCreateImageView(device, &vi, nullptr, &v) != VK_SUCCESS) return VK_NULL_HANDLE;
    viewed_images[v] = {vi};
    return v;
}

bool xenos_renderer::parts_written(u64 serial, u32 begin, u32 end, u32 pitch, u32 texel_log2, u32 width, u32 height, std::vector<VkRect2D> &parts) const {
    if (range_floor > serial) return false;
    u64 texels = 0;
    // Another surface's resolve (texels of another size or another pitch) with this one written over it since: what is left of it
    // here means nothing as this texture's texels, and the image keeps what it had there. Rise of the Tomb Raider's shadow atlas,
    // 1024x1024, a few tiles of 256x256 resolved into it each picture where a surface of 1280 had been: all of it decoded, and that
    // surface converted for it. Nothing of this one's since: all of it (it may be read so on purpose). XBOX360_PARTS_OVER=0: always.
    static const bool over = !(test_env("XBOX360_PARTS_OVER") && test_env("XBOX360_PARTS_OVER")[0] == '0');
    std::vector<std::pair<u32, u32>> own; // the bytes from the first to the last tile of each newer write of this one's
    for (auto w = range_writes.rbegin(); w != range_writes.rend() && w->serial > serial; ++w) {
        if (w->begin >= end || w->end <= begin) continue;
        if (!w->pitch) return false;
        if (w->pitch != pitch || w->texel_log2 != texel_log2) {
            if (over && std::ranges::any_of(own, [&](const auto &o) { return o.first < w->end && o.second > w->begin; })) continue;
            return false;
        }
        // Surfaces of one pitch and texel size whole 32x32 tiles apart: the one's tiles are the other's (of 8- and 16-bit
        // texels a tile is no whole step of the banks: only from the same address).
        const i64 apart = i64{w->begin} - i64{begin}, tile = i64{1024} << texel_log2, per_row = pitch / 32;
        if (apart % tile || (apart && texel_log2 < 2)) return false;
        const i64 tiles = apart / tile, row = (tiles >= 0 ? tiles : tiles - per_row + 1) / per_row, column = tiles - row * per_row;
        const i64 x0 = column * 32 + w->x, y0 = row * 32 + w->y, x1 = x0 + w->w, y1 = y0 + w->h;
        if (x1 > i64{pitch}) return false; // (on into the next row of tiles)
        const i64 left = std::max<i64>(x0, 0), top = std::max<i64>(y0, 0), right = std::min<i64>(x1, width), bottom = std::min<i64>(y1, height);
        if (right <= left || bottom <= top) continue; // (past its edges)
        if (texel_log2 >= 2)
            own.emplace_back(begin + static_cast<u32>((top / 32 * per_row + left / 32) * tile), begin + static_cast<u32>(((bottom - 1) / 32 * per_row + (right - 1) / 32 + 1) * tile));
        const VkRect2D part{{static_cast<i32>(left), static_cast<i32>(top)}, {static_cast<u32>(right - left), static_cast<u32>(bottom - top)}};
        if (std::ranges::any_of(parts, [&](const VkRect2D &p) {
                return p.offset.x <= part.offset.x && p.offset.y <= part.offset.y && p.offset.x + static_cast<i32>(p.extent.width) >= right &&
                       p.offset.y + static_cast<i32>(p.extent.height) >= bottom;
            }))
            continue;
        parts.push_back(part);
        texels += u64{part.extent.width} * part.extent.height;
        if (parts.size() > 8 || texels >= u64{width} * height) return false; // (as much as the whole)
    }
    return true;
}

// A picture's place taken. It may be bound earlier in this batch: freed with the batch. One an encode put off still reads is
// kept on until that has run or been dropped (parked_pictures), and those no longer read go with this batch.
void xenos_renderer::let_go_picture(const picture &gone, batch_resources &made) {
    const auto free = [&](const picture &p) {
        if (p.swapped) made.views.push_back(p.swapped);
        for (VkImageView v : p.reversed)
            if (v) made.views.push_back(v);
        if (p.img.handle) made.images.push_back(p.img);
    };
    std::erase_if(parked_pictures, [&](const picture &p) {
        if (picture_read(p.img.view)) return false;
        free(p);
        return true;
    });
    if (gone.img.handle && picture_read(gone.img.view)) parked_pictures.push_back(gone);
    else free(gone);
}

bool xenos_renderer::picture_for(u32 dest, u32 width, u32 height, VkFormat format, bool swap, batch_resources &made, bool storage, bool by_view) {
    picture &kept = pictures[dest];
    image &pic = kept.img;
    if (pic.handle && pic.width == width && pic.height == height && pic.format == format && kept.swap == swap && kept.storage == storage &&
        kept.by_view == by_view)
        return true;
    let_go_picture(kept, made);
    kept = {};
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.components = {VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_A};
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    // (One a view's resolve writes itself, view_dests, or a depth resolve's conversion.)
    const VkImageUsageFlags written_too = storage || by_view ? VK_IMAGE_USAGE_STORAGE_BIT : 0;
    kept.storage = storage;
    kept.by_view = by_view;
    if (!make_image(width, height, format, VK_SAMPLE_COUNT_1_BIT,
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | written_too, pic) ||
        (vi.image = pic.handle, vkCreateImageView(device, &vi, nullptr, &kept.swapped) != VK_SUCCESS)) {
        made.images.push_back(pic);
        pictures.erase(dest);
        return false;
    }
    viewed_images[kept.swapped] = {vi};
    return true;
}
