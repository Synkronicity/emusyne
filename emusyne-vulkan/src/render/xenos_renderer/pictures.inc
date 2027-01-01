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
