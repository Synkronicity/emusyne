template <typename F>
void xenos_renderer::edram_sync(VkCommandBuffer cb, target &t, i32 x0, i32 y0, i32 x1, i32 y1, F &&end_pass, pixel_rect over) {
    const u32 tw = tile_width(t.msaa, wide_target(t.depth, t.format)), th = tile_height(t.msaa), per_row = (t.pitch + tw - 1) / tw;
    t.readied = ++readies;
    t.mirror_of = 0;
    x0 = std::clamp(x0, 0, static_cast<i32>(t.width));
    x1 = std::clamp(x1, x0, static_cast<i32>(t.width));
    y0 = std::clamp(y0, 0, static_cast<i32>(t.height));
    y1 = std::clamp(y1, y0, static_cast<i32>(t.height));
    if (x1 <= x0 || y1 <= y0 || !per_row) return;
    // Every tile its own already (none of its tiles taken since it synced a rectangle holding this
    // one: a target that takes a tile marks the one it took it from): nothing to copy. Walking the
    // tiles each draw had been ~9% of the render thread at BioShock Infinite's title screen (its
    // shadow targets 8192 rows tall, 7,000 tiles a draw).
    // XBOX360_DEBUG_FULL_SYNC=1 (a debugging aid): every sync walks its tiles.
    static const bool full_sync = test_env("XBOX360_DEBUG_FULL_SYNC") != nullptr;
    if (!full_sync && t.synced_at == edram_generation && x0 >= t.synced_x0 && y0 >= t.synced_y0 && x1 <= t.synced_x1 && y1 <= t.synced_y1) return;
    // Tiles owed a trip through a view's surface (edram_owed): one written whole here owes nothing; else the trip first.
    if (edram_owed_tiles && !settling_owed) {
        std::vector<u64> surfaces;
        for (u32 ty = static_cast<u32>(y0) / th; ty * th < static_cast<u32>(y1); ++ty)
            for (u32 tx = static_cast<u32>(x0) / tw; tx * tw < static_cast<u32>(x1) && tx < per_row; ++tx) {
                const u32 k = (t.base + ty * per_row + tx) % EDRAM_TILES;
                const u64 s = edram_owed[k];
                if (!s) continue;
                if (static_cast<i32>(tx * tw) >= over.x0 && static_cast<i32>(ty * th) >= over.y0 &&
                    static_cast<i32>(std::min(tx * tw + tw, t.width)) <= over.x1 && static_cast<i32>(std::min(ty * th + th, t.height)) <= over.y1) {
                    forget_owed(k);
                    ++owed_written_over;
                    continue;
                }
                if (std::find(surfaces.begin(), surfaces.end(), s) == surfaces.end()) surfaces.push_back(s);
            }
        for (const u64 s : surfaces) settle_owed(cb, s, end_pass);
    }
    u64 marked = 0;
    // The copies, by the target they come from; those from targets of another MSAA mode.
    std::map<u64, std::vector<VkImageCopy>> copies;
    std::vector<std::pair<edram_fill, std::vector<VkRect2D>>> fills;
    std::set<u64> reinterpreted, from_depth;
    // Sources whose bits go into this target in another encoding: colour_recode's code.
    std::map<u64, u32> recoded;
    // XBOX360_SYNC_TILES=1: each sync's tiles by source, copied and not carried over.
    static const bool tiles_log = test_env("XBOX360_SYNC_TILES") != nullptr;
    std::map<u64, std::pair<u32, u32>> tile_counts;
    const VkImageAspectFlags aspect = t.depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    for (u32 ty = static_cast<u32>(y0) / th; ty * th < static_cast<u32>(y1); ++ty)
        for (u32 tx = static_cast<u32>(x0) / tw; tx * tw < static_cast<u32>(x1) && tx < per_row; ++tx) {
            const u32 k = (t.base + ty * per_row + tx) % EDRAM_TILES;
            const u64 from = edram_owner[k];
            if (from == t.key) continue;
            edram_owner[k] = t.key;
            if (t.words_tiles) t.word_tile(k, false);
            if (!from) continue;
            if (from == FILLED) {
                if (static_cast<i32>(tx * tw) >= over.x0 && static_cast<i32>(ty * th) >= over.y0 &&
                    static_cast<i32>(std::min(tx * tw + tw, t.width)) <= over.x1 && static_cast<i32>(std::min(ty * th + th, t.height)) <= over.y1) {
                    ++tiles_written_over;
                    continue;
                }
                if (tx * tw >= t.width || ty * th >= t.height) continue;
                const edram_fill &f = edram_fills[k];
                if (fills.empty() || !(fills.back().first == f)) {
                    const auto have = std::find_if(fills.begin(), fills.end(), [&](const auto &e) { return e.first == f; });
                    if (have == fills.end()) fills.push_back({f, {}});
                    else if (have != fills.end() - 1) std::iter_swap(have, fills.end() - 1);
                }
                auto &rects = fills.back().second;
                const VkRect2D r{{static_cast<i32>(tx * tw), static_cast<i32>(ty * th)}, {std::min(tw, t.width - tx * tw), std::min(th, t.height - ty * th)}};
                if (!rects.empty() && rects.back().offset.y == r.offset.y && rects.back().offset.x + static_cast<i32>(rects.back().extent.width) == r.offset.x)
                    rects.back().extent.width += r.extent.width;
                else rects.push_back(r);
                continue;
            }
            if (from != marked) {
                // Its synced rectangle no longer all its own.
                if (const auto lost = targets.find(from); lost != targets.end()) lost->second.synced_at = 0;
                marked = from;
            }
            if (static_cast<i32>(tx * tw) >= over.x0 && static_cast<i32>(ty * th) >= over.y0 &&
                static_cast<i32>(std::min(tx * tw + tw, t.width)) <= over.x1 && static_cast<i32>(std::min(ty * th + th, t.height)) <= over.y1) {
                ++tiles_written_over;
                continue;
            }
            const auto found = targets.find(from);
            if (found == targets.end()) continue;
            const bool words_there = found->second.words_tile[k];
            if (words_there) found->second.word_tile(k, false); // (another's now)
            const target &u = found->second;
            // A depth target's samples into an 8:8:8:8 colour target: their bits, by drawing (Direct3D
            // clears a colour target by writing depth and stencil over its EDRAM: BioShock Infinite's
            // light masks, each light's).
            const bool depth_bits = u.depth && word_kind(t) && (u.samples == t.samples || vk->sample_rate_shading);
            // An 8:8:8:8 colour target's samples into a depth target: their bits as depth and stencil,
            // by drawing (the stencil exported). Far Cry 3 puts its depth and stencil back into EDRAM
            // so, drawing them as colour over the depth target's tiles, and its lighting draws only
            // where that stencil is 1; not carried over, the lighting drew nowhere and the cleared
            // EDRAM under it showed white from the cage scene on.
            const bool colour_bits = word_kind(u) && t.depth && (u.samples == t.samples || vk->sample_rate_shading);
            // (A 64-bit target's tiles hold half the samples a 32-bit one's do: between those the
            // bits would have to be reinterpreted, which is not modelled.)
            // Tiles of a colour target of another kind of word (another format, or MSAA mode too): carried
            // over as bits, by drawing (colour_recode).
            const u32 recode = colour_recode(u, t);
            if (!depth_bits && !colour_bits && !recode && (u.depth != t.depth || u.img.format != t.img.format || wide_target(u.depth, u.format) != wide_target(t.depth, t.format) ||
                                (u.samples != t.samples && !vk->sample_rate_shading))) {
                // Each kind of pair said once, always: the source's depth bit, format and MSAA mode, the
                // destination's the same from bit 8; with the first pair's places.
                const u64 pair_kind = u64{u.depth} | u64{u.format & 15} << 1 | u64{u.msaa & 3} << 5 | u64{t.depth} << 8 |
                                      u64{t.format & 15} << 9 | u64{t.msaa & 3} << 13;
                report_unmodelled("xenos renderer", "EDRAM tiles a target of another kind, format, bit width or MSAA mode wrote last: not carried "
                                                    "over (no reinterpretation of its bits modelled; the value: the source's depth bit, format << 1, "
                                                    "MSAA << 5, the destination's the same from bit 8)", pair_kind);
                static std::set<u64> told;
                if (told.insert(pair_kind).second)
                    std::fprintf(stderr, "[xenos sync] not carried over: %s base %u pitch %u msaa %u format %u %ux%u -> %s base %u pitch %u msaa %u format %u %ux%u\n",
                                 u.depth ? "depth" : "colour", u.base, u.pitch, u.msaa, u.format, u.width, u.height, t.depth ? "depth" : "colour",
                                 t.base, t.pitch, t.msaa, t.format, t.width, t.height);
                if (tiles_log) ++tile_counts[from].second;
                // XBOX360_SYNC_LOG: each pair of targets once, with the cause.
                static const bool log = test_env("XBOX360_SYNC_LOG") != nullptr;
                static std::set<std::pair<u64, u64>> logged;
                if (log && logged.emplace(from, t.key).second)
                    std::fprintf(stderr, "[xenos sync] not carried over (cause %u): %s base %u pitch %u msaa %u format %u %ux%u -> %s base %u pitch %u msaa %u format %u %ux%u\n",
                                 sync_cause, u.depth ? "depth" : "colour", u.base, u.pitch, u.msaa, u.format, u.width, u.height,
                                 t.depth ? "depth" : "colour", t.base, t.pitch, t.msaa, t.format, t.width, t.height);
                continue;
            }
            // The two 2:10:10:10 encodings: their 10-bit fields carried over as bits, not values
            // (Dishonored's distortion writes its 7e3 scene's bits back as 2:10:10:10 inside its
            // particles' stencil, then draws on as 7e3).
            if (recode) recoded[from] = recode;
            const u32 utw = tile_width(u.msaa, wide_target(u.depth, u.format)), uth = tile_height(u.msaa), u_row = (u.pitch + utw - 1) / utw;
            const u32 uk = (k + EDRAM_TILES - u.base % EDRAM_TILES) % EDRAM_TILES;
            const u32 ux = uk % u_row * utw, uy = uk / u_row * uth, dx = tx * tw, dy = ty * th;
            if (ux >= u.width || uy >= u.height || dx >= t.width || dy >= t.height) continue;
            VkImageCopy r{};
            r.srcSubresource = r.dstSubresource = {aspect, 0, 0, 1};
            r.dstOffset = {static_cast<i32>(dx), static_cast<i32>(dy), 0};
            if (u.samples == t.samples && !depth_bits && !colour_bits) {
                r.srcOffset = {static_cast<i32>(ux), static_cast<i32>(uy), 0};
                r.extent = {std::min({tw, u.width - ux, t.width - dx}), std::min({th, u.height - uy, t.height - dy}), 1};
            } else {
                // Another MSAA mode over the same tiles (a 4x surface of half the width and height is
                // a single-sampled one's samples, for one): copied by drawing, sample by sample (the
                // copy's draws: xenos_edram_copy.frag). srcOffset holds the sample-space offset, the
                // extent the destination's pixels. A depth source's bits into colour the same way.
                reinterpreted.insert(from);
                if (depth_bits || colour_bits) from_depth.insert(from);
                // Between depth and colour each tile's halves are exchanged (xenos_edram_copy.frag): where the source's
                // width ends inside this tile, the other half of it lies beyond the source's host image, whose EDRAM
                // samples the image does not hold (read clamped to its edge).
                if ((depth_bits || colour_bits) && ux + utw > u.width)
                    report_unmodelled("xenos renderer", "EDRAM depth and colour bits carried over from a tile the source's width ends inside: the "
                                                        "tile's other half (exchanged between depth and colour) lies beyond the source's image, its "
                                                        "samples not held (read clamped to the image's edge; the value: the source's width)", u.width);
                static const bool log = test_env("XBOX360_SYNC_LOG") != nullptr;
                static std::set<std::pair<u64, u64>> logged;
                if (log && logged.emplace(from, t.key).second)
                    std::fprintf(stderr, "[xenos sync] %s carried over (cause %u): %s base %u pitch %u msaa %u format %u %ux%u -> base %u pitch %u msaa %u format %u %ux%u\n",
                                 depth_bits ? "depth's bits into colour" : colour_bits ? "colour's bits into depth" : "another MSAA mode", sync_cause, u.depth ? "depth" : "colour", u.base, u.pitch, u.msaa, u.format, u.width, u.height, t.base, t.pitch,
                                 t.msaa, t.format, t.width, t.height);
                const i32 usx = u.msaa == 2 ? 2 : 1, usy = u.msaa ? 2 : 1, dsx = t.msaa == 2 ? 2 : 1, dsy = t.msaa ? 2 : 1;
                r.srcOffset = {static_cast<i32>(ux) * usx - static_cast<i32>(dx) * dsx, static_cast<i32>(uy) * usy - static_cast<i32>(dy) * dsy, 0};
                const u32 wx = std::min({tw * dsx, (u.width - ux) * usx, (t.width - dx) * dsx}), wy = std::min({th * dsy, (u.height - uy) * usy, (t.height - dy) * dsy});
                r.extent = {wx / dsx, wy / dsy, 1};
                if (!r.extent.width || !r.extent.height) continue;
            }
            if (tiles_log) ++tile_counts[from].first;
            if (t.depth && (colour_bits || words_there)) {
                t.words_at = ++words_clock;
                t.word_tile(k, true);
            }
            // Joined to the region before where both continue it along a row (the source's place
            // less the destination's the same).
            auto &list = copies[from];
            if (!list.empty()) {
                VkImageCopy &p = list.back();
                const bool same_offset = u.samples == t.samples && !depth_bits && !colour_bits ? p.srcOffset.x - p.dstOffset.x == r.srcOffset.x - r.dstOffset.x &&
                                                                     p.srcOffset.y - p.dstOffset.y == r.srcOffset.y - r.dstOffset.y
                                                               : p.srcOffset.x == r.srcOffset.x && p.srcOffset.y == r.srcOffset.y;
                if (same_offset && p.dstOffset.y == r.dstOffset.y && p.extent.height == r.extent.height &&
                    p.dstOffset.x + static_cast<i32>(p.extent.width) == r.dstOffset.x) {
                    p.extent.width += r.extent.width;
                    continue;
                }
            }
            list.push_back(r);
        }
    if (tiles_log)
        for (const auto &[from, n] : tile_counts) {
            const auto found = targets.find(from);
            const target *u = found != targets.end() ? &found->second : nullptr;
            std::fprintf(stderr, "[edram tiles] batch %llu cause %u: into %s fmt %u base %u pitch %u msaa %u rect %d,%d-%d,%d from %s fmt %u base %u pitch %u msaa %u: "
                                 "%u copied%s, %u not carried over\n",
                         static_cast<unsigned long long>(batch_number), sync_cause, t.depth ? "depth" : "colour", t.format, t.base, t.pitch, t.msaa, x0, y0, x1, y1,
                         u && u->depth ? "depth" : "colour", u ? u->format : 0, u ? u->base : 0, u ? u->pitch : 0, u ? u->msaa : 0, n.first,
                         recoded.count(from) ? " (recoded)" : "", n.second);
        }
    t.synced_at = edram_generation;
    t.synced_x0 = x0, t.synced_y0 = y0, t.synced_x1 = x1, t.synced_y1 = y1;
    if (!fills.empty()) {
        // Rows of the same span joined.
        for (auto &[f, rects] : fills) {
            std::vector<VkRect2D> joined;
            for (const VkRect2D &r : rects) {
                const auto above = std::find_if(joined.begin(), joined.end(), [&](const VkRect2D &p) {
                    return p.offset.x == r.offset.x && p.extent.width == r.extent.width && p.offset.y + static_cast<i32>(p.extent.height) == r.offset.y;
                });
                if (above != joined.end()) above->extent.height += r.extent.height;
                else joined.push_back(r);
            }
            rects = std::move(joined);
        }
        end_pass();
        phase(phase_note{PHASE_CLEAR, static_cast<u8>(t.samples), static_cast<u16>(t.width), static_cast<u16>(t.height), static_cast<u32>(fills.size()), t.img.format & 0xffu});
        if (!clear_filled(cb, t, fills))
            report_unmodelled("xenos renderer", "EDRAM tiles a clear filled, used by a target its value has no way known to be held in: left as they were", t.format);
        phase(PHASE_OTHER);
    }
    if (copies.empty()) return;
    // Rows of the same span joined where both continue the one above: a few rectangles, not a
    // region per tile (each region is a copy of its own on Metal).
    for (auto &[from, regions] : copies) {
        std::vector<VkImageCopy> joined;
        const bool other_mode = reinterpreted.count(from) != 0;
        for (const auto &r : regions) {
            bool merged = false;
            for (auto &p : joined)
                if (p.dstOffset.x == r.dstOffset.x && p.extent.width == r.extent.width &&
                    (other_mode ? p.srcOffset.x == r.srcOffset.x && p.srcOffset.y == r.srcOffset.y
                                : p.srcOffset.x == r.srcOffset.x && p.srcOffset.y + static_cast<i32>(p.extent.height) == r.srcOffset.y) &&
                    p.dstOffset.y + static_cast<i32>(p.extent.height) == r.dstOffset.y) {
                    p.extent.height += r.extent.height;
                    merged = true;
                    break;
                }
            if (!merged) joined.push_back(r);
        }
        regions = std::move(joined);
        times.edram_copies += regions.size();
        recording_makeup[3] += static_cast<u32>(regions.size());
        ++recording_makeup[4];
    }
    end_pass();
    {
        u32 regions = 0;
        for (const auto &[from, list] : copies) regions += static_cast<u32>(list.size());
        const u32 from_pitch = targets.find(copies.begin()->first)->second.pitch;
        // XBOX360_SYNC_LOG=n: the first n syncs of 64 regions or more, and the draws that made them.
        static long sync_log = test_env("XBOX360_SYNC_LOG") ? std::atol(test_env("XBOX360_SYNC_LOG")) : 0;
        // XBOX360_SYNC_AFTER_DUMP=n: every sync (of any size) once a draw marked for a target dump has
        // been recorded (XBOX360_TARGET_DUMP, XBOX360_DUMP_VS, XBOX360_ZPD_DUMP), the next n of them.
        static long after_dump = test_env("XBOX360_SYNC_AFTER_DUMP") ? std::atol(test_env("XBOX360_SYNC_AFTER_DUMP")) : 0;
        const bool after = after_dump > 0 && dump_recorded;
        if (after) --after_dump;
        if ((sync_log > 0 && regions >= 64) || after) {
            if (!after) --sync_log;
            std::fprintf(stderr, "[edram sync] into %s base %u pitch %u msaa %u rect %d,%d-%d,%d from pitch %u (base %u): %u regions, cause %u",
                         t.depth ? "depth" : "colour", t.base, t.pitch, t.msaa, x0, y0, x1, y1, from_pitch,
                         targets.find(copies.begin()->first)->second.base, regions, sync_cause);
            if (const X::render_command *c = sync_command) {
                std::fprintf(stderr, "; draw prim %u count %u depthcontrol %08x stencil %08x colour mask %08x vte %08x clip %08x vport %g %g %g %g "
                                     "mode %08x",
                             c->initiator & 0x3f, c->initiator >> 16, c->reg(CTX::RB_DEPTHCONTROL), c->reg(CTX::RB_STENCILREFMASK),
                             c->reg(CTX::RB_COLOR_MASK), c->reg(CTX::PA_CL_VTE_CNTL), c->reg(CTX::PA_CL_CLIP_CNTL),
                             std::bit_cast<float>(c->reg(CTX::PA_CL_VPORT_XSCALE)), std::bit_cast<float>(c->reg(CTX::PA_CL_VPORT_XSCALE + 1)),
                             std::bit_cast<float>(c->reg(CTX::PA_CL_VPORT_XSCALE + 2)), std::bit_cast<float>(c->reg(CTX::PA_CL_VPORT_XSCALE + 3)),
                             c->reg(CTX::RB_MODECONTROL));
            }
            std::fprintf(stderr, "\n");
        }
        phase_note note{PHASE_EDRAM, static_cast<u8>(t.samples), static_cast<u16>(t.width), static_cast<u16>(t.height), regions,
                        (t.img.format & 0xffu) | u32{sync_cause} << 16 | std::min(from_pitch / 16, 255u) << 24};
        phase(note);
    }
    report_unmodelled("xenos renderer", "EDRAM shared: a target's tiles another target at overlapping EDRAM wrote last, copied in before it is used");
    const VkImageLayout kept = t.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkAccessFlags kept_access = t.depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                                              : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    const VkPipelineStageFlags kept_stage = t.depth ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                                                    : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    // Many regions: drawn in one pass, each pixel (each sample) read from its source's place.
    // XBOX360_EDRAM_BLITS=1: copied a region at a time always.
    static const bool blits = test_env("XBOX360_EDRAM_BLITS") != nullptr;
    u32 total = 0;
    for (const auto &[from, regions] : copies) total += static_cast<u32>(regions.size());
    // (What it could not do is said, the first 20 times: "it could not be done" alone told nobody why, on Intel's driver for Windows.)
    const auto cannot = [&](const char *what) {
        static int told = 0;
        if (++told <= 20)
            std::fprintf(stderr, "[xenos sync] a copy into %s base %u pitch %u msaa %u host format %u could not be drawn: %s\n", t.depth ? "depth" : "colour", t.base, t.pitch, t.msaa,
                     static_cast<unsigned>(t.img.format), what);
        return false;
    };
    const auto draw_copies = [&]() -> bool {
        // A pipeline by whether the source's depth goes into colour, and whether it is multisampled.
        VkPipeline pipelines[2][2]{};
        const auto take_pipelines = [&]() -> const char * {
            for (auto &row : pipelines) row[0] = row[1] = VK_NULL_HANDLE;
            for (const auto &[from, regions] : copies) {
                const bool source_ms = targets.find(from)->second.msaa != 0, bits = from_depth.count(from) != 0;
                VkPipeline &p = pipelines[bits][source_ms];
                if (!p && !(p = copy_pipeline(t.depth, t.msaa, t.img.format, source_ms, bits))) return "no pipeline";
                if (t.depth && stencil_by_bits && !copy_pipeline(true, t.msaa, t.img.format, source_ms, bits, true)) return "no pipeline for the stencil's bits";
            }
            return nullptr;
        };
        const bool by_bits_before = stencil_by_bits;
        const char *refused = take_pipelines();
        if (refused && stencil_by_bits != by_bits_before) refused = take_pipelines();
        if (refused) return cannot(refused);
        VkExtent2D extent{t.width, t.height};
        const VkFramebuffer fb = own_framebuffer(t, extent);
        if (!fb) return cannot("no framebuffer");
        buffer list;
        if (!make_buffer(VkDeviceSize{total} * 32, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, list)) return cannot("no buffer");
        recording_made->buffers.push_back(list);
        // A source's layouts and accesses as it is kept and as it is read (a depth source of a colour
        // target's: its own).
        const auto readable_of = [](const target &u) {
            return u.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        };
        // Each source's set and regions (instances first to first + count).
        struct source_draw {
            const target *u;
            VkDescriptorSet set;
            u32 first, count;
        };
        std::vector<source_draw> sources;
        i32 *words = static_cast<i32 *>(list.mapped);
        u32 at = 0;
        i32 bx0 = static_cast<i32>(t.width), by0 = static_cast<i32>(t.height), bx1 = 0, by1 = 0;
        for (const auto &[from, regions] : copies) {
            const target &u = targets.find(from)->second;
            VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            dai.descriptorPool = recording_pool;
            dai.descriptorSetCount = 1;
            dai.pSetLayouts = &copy_set_layout;
            VkDescriptorSet set{};
            if (vkAllocateDescriptorSets(device, &dai, &set) != VK_SUCCESS) return cannot("no descriptor set");
            const VkImageView second = u.depth ? stencil_view(u) : u.img.view;
            if (!second) return cannot("no view of the stencil");
            const VkImageLayout readable = readable_of(u);
            const VkDescriptorImageInfo images[2] = {{vk->sampler_nearest, u.img.view, readable}, {vk->sampler_nearest, second, readable}};
            const VkDescriptorBufferInfo regions_info{list.handle, 0, VK_WHOLE_SIZE};
            VkWriteDescriptorSet writes[3]{};
            for (u32 i = 0; i < 3; ++i) {
                writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                writes[i].dstSet = set;
                writes[i].dstBinding = i;
                writes[i].descriptorCount = 1;
                writes[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                if (i < 2) writes[i].pImageInfo = &images[i];
                else writes[i].pBufferInfo = &regions_info;
            }
            vkUpdateDescriptorSets(device, 3, writes, 0, nullptr);
            sources.push_back({&u, set, at, static_cast<u32>(regions.size())});
            // The sample grids (xenos_edram_copy.vert): the source's scale, then the destination's.
            const i32 usx = u.msaa == 2 ? 2 : 1, usy = u.msaa ? 2 : 1, dsx = t.msaa == 2 ? 2 : 1, dsy = t.msaa ? 2 : 1;
            const bool other_mode = reinterpreted.count(from) != 0;
            for (const VkImageCopy &r : regions) {
                i32 *w = words + 8 * at++;
                w[0] = r.dstOffset.x;
                w[1] = r.dstOffset.y;
                w[2] = static_cast<i32>(r.extent.width);
                w[3] = static_cast<i32>(r.extent.height);
                // In sample space: the same mode's pixel offset times its grid.
                w[4] = other_mode ? r.srcOffset.x : (r.srcOffset.x - r.dstOffset.x) * dsx;
                w[5] = other_mode ? r.srcOffset.y : (r.srcOffset.y - r.dstOffset.y) * dsy;
                w[6] = usx | usy << 4 | dsx << 8 | dsy << 12;
                const auto code = recoded.find(from);
                // The depth's format: a depth source's (its bits into colour), or the destination's (a
                // colour source's bits into depth).
                // Above it, the colour side's kind of word (word_kind).
                w[7] = static_cast<i32>(u.depth ? u.depth_format | word_kind(t) << 4
                                                : t.depth ? t.depth_format | word_kind(u) << 4 : code != recoded.end() ? code->second : 0);
                bx0 = std::min(bx0, r.dstOffset.x);
                by0 = std::min(by0, r.dstOffset.y);
                bx1 = std::max(bx1, r.dstOffset.x + static_cast<i32>(r.extent.width));
                by1 = std::max(by1, r.dstOffset.y + static_cast<i32>(r.extent.height));
            }
        }
        const VkAccessFlags read_access = VK_ACCESS_SHADER_READ_BIT;
        const auto source_barrier = [&](const target &u, bool to_read) {
            const VkImageLayout u_kept = u.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            const VkAccessFlags u_access = u.depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                                                   : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            const VkPipelineStageFlags u_stage = u.depth ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                                                         : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            if (to_read) target_barrier(cb, u, u_kept, readable_of(u), u_access, read_access, u_stage, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
            else target_barrier(cb, u, readable_of(u), u_kept, read_access, u_access, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, u_stage);
        };
        for (const source_draw &d : sources) source_barrier(*d.u, true);
        const VkRect2D area{{bx0, by0}, {static_cast<u32>(bx1 - bx0), static_cast<u32>(by1 - by0)}};
        VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rbi.renderPass = t.depth ? pass_for(formats{}, t.msaa) : colour_pass(t.img.format, t.msaa);
        rbi.framebuffer = fb;
        rbi.renderArea = area;
        vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        {
            const target *one[1] = {&t};
            census_pass(0, extent, one, 1);
        }
        ++recording_makeup[2];
        const VkViewport viewport{0.0f, 0.0f, static_cast<float>(extent.width), static_cast<float>(extent.height), 0.0f, 1.0f};
        vkCmdSetViewport(cb, 0, 1, &viewport);
        vkCmdSetScissor(cb, 0, 1, &area);
        const float size[2] = {static_cast<float>(extent.width), static_cast<float>(extent.height)};
        vkCmdPushConstants(cb, copy_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof size, size);
        for (const source_draw &d : sources) {
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines[d.u->depth != t.depth][d.u->msaa != 0]);
            command_recording::forget_state(cb);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, copy_layout, 0, 1, &d.set, 0, nullptr);
            const auto bit_is = [&](i32 bit) { vkCmdPushConstants(cb, copy_layout, VK_SHADER_STAGE_FRAGMENT_BIT, sizeof size, sizeof bit, &bit); };
            if (t.depth && stencil_by_bits) bit_is(-1);
            vkCmdDraw(cb, 4, d.count, 0, d.first);
            if (t.depth && stencil_by_bits) {
                ++stencil_bit_copies;
                vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, copy_pipeline(true, t.msaa, t.img.format, d.u->msaa != 0, d.u->depth != t.depth, true));
                command_recording::forget_state(cb);
                for (i32 bit = 0; bit < 8; ++bit) {
                    vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 1u << bit);
                    bit_is(bit);
                    vkCmdDraw(cb, 4, d.count, 0, d.first);
                }
            }
        }
        vkCmdEndRenderPass(cb);
        for (const source_draw &d : sources) source_barrier(*d.u, false);
        return true;
    };
    // Copies from another MSAA mode can only be drawn: dropped (reported) where they cannot be.
    const bool can_draw = recording_pool && (t.depth || (t.img.format != VK_FORMAT_R32_SFLOAT && t.img.format != VK_FORMAT_R32G32_SFLOAT)) &&
                          (vk->sample_rate_shading || (!t.msaa && reinterpreted.empty()));
    if ((!reinterpreted.empty() || !recoded.empty() || (!blits && total >= 8)) && can_draw && draw_copies()) {
        phase(PHASE_OTHER);
        return;
    }
    // The other encoding's tiles are another host format: they can only be drawn.
    for (const auto &[from, code] : recoded) {
        report_unmodelled("xenos renderer", "EDRAM tiles a colour target of another kind of word wrote last: not carried over "
                                            "(it can only be drawn here, and that could not be done)", code);
        copies.erase(from);
    }
    if (copies.empty()) {
        phase(PHASE_OTHER);
        return;
    }
    for (const u64 from : reinterpreted) {
        report_unmodelled("xenos renderer", "EDRAM tiles a target of another MSAA mode wrote last: not carried over (it can only be drawn here, and that could not be done)");
        copies.erase(from);
    }
    target_barrier(cb, t, kept, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kept_access, VK_ACCESS_TRANSFER_WRITE_BIT, kept_stage,
            VK_PIPELINE_STAGE_TRANSFER_BIT);
    for (auto &[from, regions] : copies) {
        const target &u = targets.find(from)->second;
        target_barrier(cb, u, kept, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, kept_access, VK_ACCESS_TRANSFER_READ_BIT, kept_stage,
                VK_PIPELINE_STAGE_TRANSFER_BIT);
        vkCmdCopyImage(cb, u.img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       static_cast<u32>(regions.size()), regions.data());
        target_barrier(cb, u, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, kept, VK_ACCESS_TRANSFER_READ_BIT, kept_access,
                VK_PIPELINE_STAGE_TRANSFER_BIT, kept_stage);
    }
    target_barrier(cb, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kept, VK_ACCESS_TRANSFER_WRITE_BIT, kept_access,
            VK_PIPELINE_STAGE_TRANSFER_BIT, kept_stage);
    phase(PHASE_OTHER);
}
