bool xenos_renderer::cut_by_pages(const deferred_encode &e) {
    // XBOX360_CUT_ENCODES=0 (a test's): none.
    static const bool on = !(test_env("XBOX360_CUT_ENCODES") && test_env("XBOX360_CUT_ENCODES")[0] == '0');
    return on && e.picture && !e.words && e.extent && e.pitch && !(e.dest & 0xfff) && !(e.info & 8) && X::texel_bytes_log2((e.info >> 7) & 0x3f) == 2;
}

bool xenos_renderer::writes_pages(const deferred_encode &e, u64 first, u64 last) {
    const u64 at = e.dest >> 12;
    if (!cut_by_pages(e)) return !e.extent || (at < last && (u64{e.dest} + e.extent + 0xfff) >> 12 > first);
    const u64 across = (e.pitch + 31) / 32, left = e.rect_x / 32, right = (e.rect_x + e.rect_w + 31) / 32;
    const u64 top = e.rect_y / 32, bottom = (e.rect_y + e.rect_h + 31) / 32;
    if (at + (bottom - 1) * across + right <= first || at + top * across + left >= last) return false;
    for (u64 row = std::max(top, first > at ? (first - at) / across : 0); row < bottom && at + row * across + left < last; ++row)
        if (at + row * across + right > first) return true;
    return false;
}

void xenos_renderer::cut_encode(const deferred_encode &e, u64 first, u64 last, std::vector<deferred_encode> *in, std::vector<deferred_encode> &out) {
    const u64 at = e.dest >> 12, across = (e.pitch + 31) / 32;
    const u32 left = e.rect_x / 32, right = (e.rect_x + e.rect_w + 31) / 32, top = e.rect_y / 32, bottom = (e.rect_y + e.rect_h + 31) / 32;
    const auto part = [&](u32 x0, u32 x1, u32 y0, u32 y1, bool inside) {
        if (x0 >= x1 || y0 >= y1 || (inside && !in)) return;
        deferred_encode p = e;
        p.rect_x = std::max(e.rect_x, x0 * 32), p.rect_y = std::max(e.rect_y, y0 * 32);
        p.rect_w = std::min(e.rect_x + e.rect_w, x1 * 32) - p.rect_x, p.rect_h = std::min(e.rect_y + e.rect_h, y1 * 32) - p.rect_y;
        p.groups_x = (p.rect_w + 7) / 8, p.groups_y = (p.rect_h + 7) / 8;
        const u32 rect[4] = {p.rect_x, p.rect_y, p.rect_w, p.rect_h}; // (resolve_push begins with them)
        std::memcpy(p.push.data(), rect, sizeof rect);
        (inside ? *in : out).push_back(std::move(p));
    };
    // Each row of tiles: what of it lies before the pages, in them and past them. Rows alike are one part.
    u32 begun = top, from = 0, to = 0;
    const auto rows = [&](u32 end) {
        part(left, from, begun, end, false), part(from, to, begun, end, true), part(to, right, begun, end, false);
        begun = end;
    };
    for (u32 row = top; row < bottom; ++row) {
        const u64 begin = at + row * across;
        const u32 a = static_cast<u32>(std::clamp<u64>(first > begin ? first - begin : 0, left, right));
        const u32 b = static_cast<u32>(std::clamp<u64>(last > begin ? last - begin : 0, a, right));
        if (row != top && (a != from || b != to)) rows(row);
        from = a, to = b;
    }
    rows(bottom);
}

// The batch being recorded leaves the copy's bytes in it but for those of the encodes still put off.
void xenos_renderer::mark_ready(gpu_memory &m) {
    m.writer = submissions + 1; // the batch being recorded
    // The pages those put off still write (writes_pages), as runs in order: looked for once, and each copy's pages walked beside them.
    // (Each open page asked every encode until 2026-12-31: a quarter of the render thread's work on Rise of the Tomb Raider's ridge.)
    std::vector<std::pair<u64, u64>> put_off;
    for (const deferred_encode &e : m.pending) {
        const u64 at = e.dest >> 12;
        if (!e.extent) put_off.emplace_back(0, ~0ull);
        else if (!cut_by_pages(e)) put_off.emplace_back(at, (u64{e.dest} + e.extent + 0xfff) >> 12);
        else {
            const u64 across = (e.pitch + 31) / 32, left = e.rect_x / 32, right = (e.rect_x + e.rect_w + 31) / 32;
            for (u64 row = e.rect_y / 32; row < (e.rect_y + e.rect_h + 31) / 32; ++row) {
                const std::pair<u64, u64> run{at + row * across + left, at + row * across + right};
                if (!put_off.empty() && put_off.back().second == run.first) put_off.back().second = run.second;
                else put_off.push_back(run);
            }
        }
    }
    std::ranges::sort(put_off);
    // Its pages' bytes are there once this batch is done: not those one left put off still writes.
    const std::lock_guard held(kept_lock);
    for (auto &[base, k] : kept_copies) {
        if (k.bytes.handle != m.bytes.handle) continue;
        const u64 first = u64{base} >> 12;
        u64 until = 0; // where the runs that begin at or before the page end
        for (size_t i = 0, next = 0; i < k.pages.size(); ++i) {
            if (k.pages[i].ready != kept_copy::NOT_READY) continue;
            for (; next < put_off.size() && put_off[next].first <= first + i; ++next) until = std::max(until, put_off[next].second);
            if (until <= first + i) k.pages[i].ready = m.writer;
        }
    }
}

void xenos_renderer::drop_pages(gpu_memory &m, const page_ranges &over) {
    bool any = false;
    for (const auto &[first, last] : over) {
        if (std::ranges::none_of(m.pending, [&](const deferred_encode &e) { return cut_by_pages(e) && writes_pages(e, first, last); })) continue;
        std::vector<deferred_encode> stay;
        for (deferred_encode &e : m.pending)
            if (cut_by_pages(e) && writes_pages(e, first, last)) cut_encode(e, first, last, nullptr, stay), ++encodes_cut;
            else stay.push_back(std::move(e));
        m.pending = std::move(stay);
        any = true;
    }
    if (any) mark_ready(m);
}

void xenos_renderer::mark_put_off(const gpu_memory &m, kept_copy &k, u32 base, u64 first, u64 last) {
    const auto mark = [&](u64 from, u64 to) {
        for (u64 page = std::max(from, first); page < std::min(to, last); ++page)
            if (const u64 i = page - (base >> 12); i < k.pages.size()) k.pages[i].ready = kept_copy::NOT_READY;
    };
    for (const deferred_encode &e : m.pending) {
        const u64 at = e.dest >> 12, across = (e.pitch + 31) / 32;
        if (!cut_by_pages(e)) {
            mark(at, e.extent ? (u64{e.dest} + e.extent + 0xfff) >> 12 : last);
            continue;
        }
        for (u64 row = e.rect_y / 32; row * 32 < u64{e.rect_y} + e.rect_h; ++row) mark(at + row * across + e.rect_x / 32, at + row * across + (e.rect_x + e.rect_w + 31) / 32);
    }
}

bool xenos_renderer::flush_encodes(VkCommandBuffer cb, VkDescriptorPool pool, batch_resources &made, gpu_memory &m, bool timed, u64 lo, u64 hi) {
    if (m.pending.empty()) return true;
    std::vector<deferred_encode> run;
    const u64 page_lo = lo >> 12, page_hi = (std::min<u64>(hi, u64{1} << 32) + 0xfff) >> 12;
    if (lo == 0 && hi == ~0ull) {
        run = std::move(m.pending);
        m.pending.clear();
    } else if (std::ranges::all_of(m.pending, [&](const deferred_encode &e) { return cut_by_pages(e) || !writes_pages(e, page_lo, page_hi); })) {
        // Their parts in those pages alone.
        if (std::ranges::none_of(m.pending, [&](const deferred_encode &e) { return writes_pages(e, page_lo, page_hi); })) return true;
        std::vector<deferred_encode> stay;
        for (deferred_encode &e : m.pending)
            if (writes_pages(e, page_lo, page_hi)) cut_encode(e, page_lo, page_hi, &run, stay), ++encodes_cut;
            else stay.push_back(std::move(e));
        m.pending = std::move(stay);
    } else {
        // (Newest first: one chosen adds its own bytes to what the older ones are looked at for. One whose extent is not
        // known counts as the whole copy.)
        std::vector<std::pair<u64, u64>> wanted{{lo, hi}};
        std::vector<char> chosen(m.pending.size());
        bool any = false;
        for (size_t i = m.pending.size(); i-- > 0;) {
            const deferred_encode &e = m.pending[i];
            const u64 from = e.dest, to = e.extent ? u64{e.dest} + e.extent : ~0ull;
            if (std::ranges::any_of(wanted, [&](const auto &w) { return from < w.second && to > w.first; })) chosen[i] = 1, any = true, wanted.emplace_back(from, to);
        }
        if (!any) return true;
        std::vector<deferred_encode> stay;
        for (size_t i = 0; i < m.pending.size(); ++i) (chosen[i] ? run : stay).push_back(std::move(m.pending[i]));
        m.pending = std::move(stay);
    }
    mark_ready(m);
    if (run.empty()) return true;
    const phase_note was = phase_now;
    if (timed && times.phases) phase(PHASE_ENCODE);
    // The pixels' copies and earlier writes into the copy before the encodes; each encode after the last (they may
    // overlap: the newest last).
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    {
        VkPipelineStageFlags a = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, b = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        widen(a, b, mb.srcAccessMask, mb.dstAccessMask);
        vkCmdPipelineBarrier(cb, a, b, 0, 1, &mb, 0, nullptr, 0, nullptr);
    }
    VkPipeline bound = VK_NULL_HANDLE;
    bool ok = true, first = true;
    for (auto &e : run) {
        if (ok) {
            // (One whose pixels are its picture's: the direct pass, from the picture.)
            const bool pictured = e.picture != VK_NULL_HANDLE;
            VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            dai.descriptorPool = pool;
            dai.descriptorSetCount = 1;
            dai.pSetLayouts = pictured ? &resolve_direct_set_layout : &resolve_set_layout;
            VkDescriptorSet set{};
            if (vkAllocateDescriptorSets(device, &dai, &set) != VK_SUCCESS) {
                ok = false;
            } else {
                const VkDescriptorImageInfo from_picture{vk->sampler_nearest, e.words ? e.words : e.picture, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                const VkDescriptorBufferInfo infos[3] = {{e.pixels.handle, 0, VK_WHOLE_SIZE},
                                                         {e.stencil.handle ? e.stencil.handle : dummy_vertices.handle, 0, VK_WHOLE_SIZE},
                                                         {m.bytes.handle, 0, VK_WHOLE_SIZE}};
                VkWriteDescriptorSet writes[3]{};
                for (u32 i = 0; i < 3; ++i)
                    writes[i] = pictured && i < 2
                                    ? VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &from_picture, nullptr, nullptr}
                                    : VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &infos[i], nullptr};
                vkUpdateDescriptorSets(device, 3, writes, 0, nullptr);
                if (const VkPipeline own = e.words ? words_pipeline : pictured ? resolve_direct_pipelines[0] : resolve_pipeline; own != bound)
                    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, bound = own);
                const VkPipelineLayout own_layout = pictured ? resolve_direct_layout : resolve_layout;
                if (!first) {
                    VkMemoryBarrier between{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                    between.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                    between.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
                    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &between, 0, nullptr, 0, nullptr);
                }
                first = false;
                vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, own_layout, 0, 1, &set, 0, nullptr);
                vkCmdPushConstants(cb, own_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, static_cast<u32>(e.push.size()), e.push.data());
                vkCmdDispatch(cb, e.groups_x, e.groups_y, 1);
                ++recording_makeup[6];
                ++encodes_flushed;
            }
        }
        if (e.pixels.handle) made.buffers.push_back(e.pixels);
        if (e.stencil.handle) made.buffers.push_back(e.stencil);
    }
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, 1, &mb, 0, nullptr, 0, nullptr);
    if (timed && times.phases) phase(was);
    return ok;
}

bool xenos_renderer::picture_read(VkImageView picture) const {
    for (const auto &[base, m] : memories)
        for (const deferred_encode &e : m.pending)
            if (e.picture == picture) return true;
    return false;
}

// Those that read the picture's pixels in that rectangle.
bool xenos_renderer::flush_picture_readers(VkCommandBuffer cb, VkDescriptorPool pool, batch_resources &made, VkImageView picture, u32 x, u32 y, u32 w, u32 h) {
    bool ok = true;
    for (auto &[base, m] : memories)
        if (std::ranges::any_of(m.pending, [&](const deferred_encode &e) {
                const u32 ex = e.picture_x + e.rect_x, ey = e.picture_y + e.rect_y;
                return e.picture == picture && ex < x + w && x < ex + e.rect_w && ey < y + h && y < ey + e.rect_h;
            })) ok &= flush_encodes(cb, pool, made, m, false);
    return ok;
}

void xenos_renderer::drop_encodes(batch_resources &made, gpu_memory &m) {
    for (auto &e : m.pending) {
        if (e.pixels.handle) made.buffers.push_back(e.pixels);
        if (e.stencil.handle) made.buffers.push_back(e.stencil);
        ++encodes_dropped;
    }
    m.pending.clear();
}
