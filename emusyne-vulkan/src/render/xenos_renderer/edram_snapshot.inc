namespace {
// A colour target's host bytes a pixel (its image's format); a depth target's depth aspect is 4.
u32 host_bytes(VkFormat format) {
    return format == VK_FORMAT_R32G32B32A32_SFLOAT ? 16
           : format == VK_FORMAT_R16G16B16A16_SFLOAT || format == VK_FORMAT_R16G16B16A16_UNORM || format == VK_FORMAT_R32G32_SFLOAT ? 8 : 4;
}
}

// A dump's seeds (edram_seeds): every target holding EDRAM's latest contents somewhere, read back
// once every batch before is done. A multisampled holder's tiles go first to a single-sampled twin
// over the same tiles (a 4x target of pitch P: one of pitch 2P and twice the rows; 2x: pitch P, twice
// the rows), copied sample for sample by edram_sync's draws, the twin holding them from then on (the
// running game's next draw into the holder copies them back, exactly).
bool xenos_renderer::snapshot_edram(const std::string &path, std::string &error) {
    submit_drain();
    complete(true);
    const auto kept_of = [](const target &t) {
        return t.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    };
    const auto access_of = [](const target &t) -> VkAccessFlags {
        return t.depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                       : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    };
    const auto stage_of = [](const target &t) -> VkPipelineStageFlags {
        return t.depth ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                       : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    };
    // (A tile owed a view's trip, edram_owed, goes into the seeds as its owner holds it: finer than EDRAM's words by what
    // the trip would have rounded off, so a replay may begin a step of the last bit from the run there.)
    std::vector<u64> multisampled;
    for (const u64 key : edram_owner)
        if (key && std::find(multisampled.begin(), multisampled.end(), key) == multisampled.end())
            if (const auto it = targets.find(key); it != targets.end() && it->second.msaa) multisampled.push_back(key);
    u32 twinned = 0, not_twinned = 0;
    if (!multisampled.empty()) {
        // The twins made first: making or growing one records and waits on a command buffer of its own.
        std::vector<std::pair<u64, u64>> twins;
        for (const u64 key : multisampled) {
            const target &u = targets.find(key)->second;
            if (!vk->sample_rate_shading || (!u.depth && (u.img.format == VK_FORMAT_R32_SFLOAT || u.img.format == VK_FORMAT_R32G32_SFLOAT))) {
                report_unmodelled("xenos renderer", "a dump's seeds: a multisampled target this host cannot copy sample by sample (left out: its tiles start as zeros in the replay)");
                ++not_twinned;
                continue;
            }
            const bool depth = u.depth;
            const u32 base = u.base, pitch = u.msaa == 2 ? 2 * u.pitch : u.pitch, format = u.format, rows = 2 * u.height, z = u.depth_format;
            target *twin = target_for(depth, base, pitch, 0, format, rows, error);
            if (!twin) return false;
            twin->depth_format = z;
            twins.emplace_back(key, twin->key);
        }
        in_flight &slot = slots[next_slot]; // free: every batch has retired
        vkResetDescriptorPool(device, slot.pool, 0);
        recording_pool = slot.pool;
        recording_made = &slot.made;
        const VkQueryPool timing = phase_pool;
        phase_pool = VK_NULL_HANDLE;
        VkCommandBuffer cb = vk->begin_oneshot();
        for (const auto &[from, to] : twins) {
            target &twin = targets.find(to)->second;
            const u32 tw = tile_width(0, wide_target(twin.depth, twin.format)), per_row = (twin.pitch + tw - 1) / tw;
            const auto held = [&](u32 ty, u32 tx) { return edram_owner[(twin.base + ty * per_row + tx) % EDRAM_TILES] == from; };
            for (u32 ty = 0; per_row && ty * 16 < twin.height; ++ty)
                for (u32 tx = 0; tx < per_row;) {
                    if (!held(ty, tx)) {
                        ++tx;
                        continue;
                    }
                    u32 end = tx + 1;
                    while (end < per_row && held(ty, end)) ++end;
                    edram_sync(cb, twin, static_cast<i32>(tx * tw), static_cast<i32>(ty * 16), static_cast<i32>(end * tw),
                               static_cast<i32>(ty * 16 + 16), [] {}, pixel_rect{});
                    tx = end;
                }
            ++twinned;
        }
        end_oneshot(cb);
        free_made(slot.made);
        vkResetDescriptorPool(device, slot.pool, 0);
        recording_pool = VK_NULL_HANDLE;
        recording_made = nullptr;
        phase_pool = timing;
    }
    // Each holder now single-sampled: its rows down to its last tile held, and each tile's holder.
    X::edram_seeds seeds;
    seeds.host_depth_format = static_cast<u32>(depth_format);
    std::vector<u64> keys;
    std::map<u64, u32> index;
    u32 held_tiles = 0;
    for (u32 k = 0; k < EDRAM_TILES; ++k) {
        const u64 key = edram_owner[k];
        const auto it = key ? targets.find(key) : targets.end();
        if (it == targets.end() || it->second.msaa) continue;
        const target &t = it->second;
        const u32 tw = tile_width(0, wide_target(t.depth, t.format)), per_row = (t.pitch + tw - 1) / tw;
        if (!per_row) continue;
        const auto [at, made] = index.try_emplace(key, static_cast<u32>(seeds.targets.size()));
        if (made) {
            X::edram_seeds::target s;
            s.depth = t.depth;
            s.base = t.base, s.pitch = t.pitch, s.format = t.format, s.depth_format = t.depth_format, s.width = t.width;
            s.bytes_per_pixel = t.depth ? 4 : host_bytes(t.img.format);
            seeds.targets.push_back(std::move(s));
            keys.push_back(key);
        }
        X::edram_seeds::target &s = seeds.targets[at->second];
        const u32 rel = (k + EDRAM_TILES - t.base % EDRAM_TILES) % EDRAM_TILES;
        s.rows = std::max(s.rows, std::min((rel / per_row + 1) * 16, t.height));
        seeds.owner[k] = at->second + 1;
        ++held_tiles;
    }
    struct read {
        buffer pixels, stencil;
    };
    std::vector<read> reads(keys.size());
    const auto free_reads = [&] {
        for (auto &r : reads) free_buffer(r.pixels), free_buffer(r.stencil);
    };
    VkCommandBuffer cb = vk->begin_oneshot();
    for (size_t n = 0; n < keys.size(); ++n) {
        const target &t = targets.find(keys[n])->second;
        const X::edram_seeds::target &s = seeds.targets[n];
        const VkDeviceSize count = VkDeviceSize{t.width} * s.rows;
        if (!make_buffer(count * s.bytes_per_pixel, VK_BUFFER_USAGE_TRANSFER_DST_BIT, reads[n].pixels) ||
            (t.depth && !make_buffer((count + 3) & ~VkDeviceSize{3}, VK_BUFFER_USAGE_TRANSFER_DST_BIT, reads[n].stencil))) {
            end_oneshot(cb);
            free_reads();
            error = "xenos renderer: no memory to read EDRAM's targets back";
            return false;
        }
        target_barrier(cb, t, kept_of(t), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, access_of(t), VK_ACCESS_TRANSFER_READ_BIT, stage_of(t),
                VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy r{};
        r.imageSubresource = {t.depth ? VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT} : VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT}, 0, 0, 1};
        r.imageExtent = {t.width, s.rows, 1};
        vkCmdCopyImageToBuffer(cb, t.img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, reads[n].pixels.handle, 1, &r);
        if (t.depth) {
            r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
            vkCmdCopyImageToBuffer(cb, t.img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, reads[n].stencil.handle, 1, &r);
        }
        target_barrier(cb, t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, kept_of(t), VK_ACCESS_TRANSFER_READ_BIT, access_of(t),
                VK_PIPELINE_STAGE_TRANSFER_BIT, stage_of(t));
    }
    end_oneshot(cb);
    size_t bytes = 0;
    for (size_t n = 0; n < keys.size(); ++n) {
        X::edram_seeds::target &s = seeds.targets[n];
        const size_t count = size_t{s.width} * s.rows;
        vmaInvalidateAllocation(vk->allocator, reads[n].pixels.allocation, 0, VK_WHOLE_SIZE);
        const u8 *p = static_cast<const u8 *>(reads[n].pixels.mapped);
        s.pixels.assign(p, p + count * s.bytes_per_pixel);
        if (s.depth) {
            vmaInvalidateAllocation(vk->allocator, reads[n].stencil.allocation, 0, VK_WHOLE_SIZE);
            const u8 *q = static_cast<const u8 *>(reads[n].stencil.mapped);
            s.stencil.assign(q, q + count);
        }
        bytes += s.pixels.size() + s.stencil.size();
    }
    free_reads();
    if (!seeds.save(path, error)) return false;
    std::fprintf(stderr, "[xenos seeds] %zu targets hold %u of EDRAM's tiles (%u multisampled ones copied into single-sampled twins, %u left out): "
                         "%.1f MB to %s\n",
                 seeds.targets.size(), held_tiles, twinned, not_twinned, static_cast<double>(bytes) / 1048576.0, path.c_str());
    return true;
}

// A replay's EDRAM from a dump's seeds: each target made and filled, each tile's holder set, and
// nothing counted synced (each target brings its tiles in from their holders when next used).
bool xenos_renderer::seed_edram(const X::edram_seeds &seeds, std::string &error) {
    submit_drain();
    complete(true);
    std::vector<u64> keys(seeds.targets.size());
    u32 left_out = 0;
    for (size_t n = 0; n < seeds.targets.size(); ++n) {
        const X::edram_seeds::target &s = seeds.targets[n];
        const size_t count = size_t{s.width} * s.rows;
        // An 8:8:8:8 gamma target's seed as its bytes (a dump from before gamma_as_linear, or from a host
        // without it) into its 8:8:8:8 alias: the gamma target takes them from there, decoded (edram_sync).
        const u32 format = !s.depth && s.format == 1 && s.bytes_per_pixel == 4 ? 0 : s.format;
        // (A 2:10:10:10 unsigned normalised target's seeds from before its host format was 10:10:10:2:
        // half floats, packed as they are put in.)
        const bool fits = s.rows && s.width == s.pitch && s.pixels.size() == count * s.bytes_per_pixel &&
                          (s.depth ? seeds.host_depth_format == static_cast<u32>(depth_format) && s.stencil.size() == count
                                   : host_bytes(color_format(format)) == s.bytes_per_pixel || (format == 2 && s.bytes_per_pixel == 8));
        if (!fits) {
            report_unmodelled("xenos renderer", "a dump's seed target this host cannot take (another depth format or pixel size): left out, its tiles zeros");
            ++left_out;
            continue;
        }
        target *t = target_for(s.depth, s.base, s.pitch, 0, format, s.rows, error);
        if (!t) return false;
        t->depth_format = s.depth_format;
        keys[n] = t->key;
    }
    std::vector<buffer> staging;
    const auto free_staging = [&] {
        for (auto &b : staging) free_buffer(b);
    };
    const auto upload = [&](const std::vector<u8> &bytes) -> VkBuffer {
        buffer b;
        if (!make_buffer(std::max<size_t>(bytes.size(), 4), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, b)) return VK_NULL_HANDLE;
        std::memcpy(b.mapped, bytes.data(), bytes.size());
        vmaFlushAllocation(vk->allocator, b.allocation, 0, VK_WHOLE_SIZE);
        staging.push_back(b);
        return b.handle;
    };
    VkCommandBuffer cb = vk->begin_oneshot();
    for (size_t n = 0; n < keys.size(); ++n) {
        if (!keys[n]) continue;
        const X::edram_seeds::target &s = seeds.targets[n];
        const target &t = targets.find(keys[n])->second;
        std::vector<u8> packed;
        if (!s.depth && t.img.format == PACKED10_FORMAT && s.bytes_per_pixel == 8) {
            packed.resize(s.pixels.size() / 2);
            const auto unorm = [](u16 h, float steps) {
                const float v = half_to_float(h);
                return static_cast<u32>(std::nearbyint(std::clamp(std::isnan(v) ? 0.0f : v, 0.0f, 1.0f) * steps));
            };
            for (size_t i = 0; i < packed.size() / 4; ++i) {
                u16 h[4];
                std::memcpy(h, s.pixels.data() + 8 * i, 8);
                const u32 word = unorm(h[0], 1023.0f) | unorm(h[1], 1023.0f) << 10 | unorm(h[2], 1023.0f) << 20 | unorm(h[3], 3.0f) << 30;
                std::memcpy(packed.data() + 4 * i, &word, 4);
            }
        }
        const VkBuffer pixels = upload(packed.empty() ? s.pixels : packed), stencil = s.depth ? upload(s.stencil) : VK_NULL_HANDLE;
        if (!pixels || (s.depth && !stencil)) {
            end_oneshot(cb);
            free_staging();
            error = "xenos renderer: no memory to seed EDRAM's targets";
            return false;
        }
        const VkImageLayout kept = t.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        const VkAccessFlags kept_access = t.depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                                                  : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        const VkPipelineStageFlags kept_stage = t.depth ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                                                        : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        target_barrier(cb, t, kept, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kept_access, VK_ACCESS_TRANSFER_WRITE_BIT, kept_stage,
                VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy r{};
        r.imageSubresource = {t.depth ? VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT} : VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT}, 0, 0, 1};
        r.imageExtent = {s.width, s.rows, 1};
        vkCmdCopyBufferToImage(cb, pixels, t.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        if (t.depth) {
            r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
            vkCmdCopyBufferToImage(cb, stencil, t.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        }
        target_barrier(cb, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kept, VK_ACCESS_TRANSFER_WRITE_BIT, kept_access,
                VK_PIPELINE_STAGE_TRANSFER_BIT, kept_stage);
    }
    end_oneshot(cb);
    free_staging();
    u32 held = 0;
    for (u32 k = 0; k < EDRAM_TILES; ++k) {
        const u32 o = seeds.owner[k];
        edram_owner[k] = o && o <= keys.size() ? keys[o - 1] : 0;
        held += edram_owner[k] != 0;
    }
    edram_owed.fill(0);
    edram_owed_tiles = 0;
    owed_rects.clear();
    ++edram_generation;
    for (auto &[key, t] : targets) t.synced_at = 0;
    std::fprintf(stderr, "[xenos seeds] EDRAM seeded: %zu targets hold %u tiles (%u left out)\n", seeds.targets.size() - left_out, held, left_out);
    return true;
}
