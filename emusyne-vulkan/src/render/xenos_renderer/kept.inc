// A resolve's rectangle into RAM (`out`, its destination's first byte) from the GPU's encoding of
// its macro tiles: each 32x32-texel tile wholly inside the rectangle copied at once, the edges' texels
// one by one. With `check` (the CPU's conversion of the same, XBOX360_VERIFY_ENCODE), the texels are
// compared with it first: the count that differ.
u32 xenos_renderer::store_encoded(const readback &r, u8 *out, const u8 *check) {
    const auto *enc = static_cast<const u8 *>(r.encoded.mapped);
    vmaInvalidateAllocation(vk->allocator, r.encoded.allocation, 0, VK_WHOLE_SIZE);
    const u32 format = (r.info >> 7) & 0x3f;
    // The destination format's texel (the 16-bit formats two bytes, 8 one, 16:16:16:16 and 32:32 eight).
    const u32 log2b = X::texel_bytes_log2(format), texel = 1u << log2b, tile = 1024u << log2b;
    const u32 per_row = ((r.pitch + 31) & ~31u) >> 5;
    const size_t limit = size_t{r.extent}, from = r.encoded_from, end = from + r.encoded.size;
    const u32 x_end = r.rect_x + r.rect_w, y_end = r.rect_y + r.rect_h;
    u32 differ = 0;
    if (!r.rect_w || !r.rect_h) return 0;
    // XBOX360_ENCODE_SKIPS=1: each resolve whose rectangle's texels were not all stored (outside the
    // range read back, or past its extent), its first 300.
    static const bool count_skips = test_env("XBOX360_ENCODE_SKIPS") != nullptr;
    u64 skipped_range = 0, skipped_limit = 0;
    const auto report_skips = [&] {
        static u32 reported = 0;
        if (!count_skips || (!skipped_range && !skipped_limit) || reported >= 300) return;
        ++reported;
        std::fprintf(stderr, "[xenos renderer] encode skips: resolve into %08x format %u pitch %u rect (%u,%u) %ux%u extent %08x read %08zx+%08zx: "
                             "%llu texels outside the range read, %llu past the extent\n",
                     r.address, format, r.pitch, r.rect_x, r.rect_y, r.rect_w, r.rect_h, r.extent, from, static_cast<size_t>(r.encoded.size),
                     static_cast<unsigned long long>(skipped_range), static_cast<unsigned long long>(skipped_limit));
    };
    if (log2b < 2) {
        // One- and two-byte texels: a 32x32 tile's bytes interleave with its neighbours' (each spans
        // 2.5 or 3 KB), and a texel shares its 32-bit word, so each texel's bytes are merged into
        // RAM's word as the endian mode places them there (the CPU's conversion does the same).
        const u32 mode = r.info & 3;
        const auto swap = [&](u32 v) {
            switch (mode) {
                case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
                case 2: return std::byteswap(v);
                case 3: return (v << 16) | (v >> 16);
                default: return v;
            }
        };
        const u32 ones = (1u << (8u << log2b)) - 1;
        for (u32 y = r.rect_y; y < y_end; ++y)
            for (u32 x = r.rect_x; x < x_end; ++x) {
                const size_t t = size_t{X::tiled_offset_2d(x, y, r.pitch, log2b)} << log2b, w = t & ~size_t{3};
                if (w + 4 > limit) { ++skipped_limit; continue; }
                if (w < from || w + 4 > end) { ++skipped_range; continue; }
                const u32 mask = swap(ones << (8 * static_cast<u32>(t & 3)));
                u32 e, o;
                std::memcpy(&e, enc + (w - from), 4);
                std::memcpy(&o, out + w, 4);
                if (check) {
                    u32 c;
                    std::memcpy(&c, check + w, 4);
                    differ += ((c ^ e) & mask) != 0;
                }
                o = (o & ~mask) | (e & mask);
                std::memcpy(out + w, &o, 4);
            }
        jsm::g_ram_write_log.note(out, limit);
        report_skips();
        return differ;
    }
    for (u32 my = r.rect_y >> 5; my <= (y_end - 1) >> 5; ++my) {
        const u32 y0 = std::max(r.rect_y, my << 5), y1 = std::min(y_end, (my + 1) << 5);
        for (u32 mx = r.rect_x >> 5; mx <= (x_end - 1) >> 5; ++mx) {
            const u32 x0 = std::max(r.rect_x, mx << 5), x1 = std::min(x_end, (mx + 1) << 5);
            const size_t at = size_t{mx + my * per_row} * tile;
            if (x1 - x0 == 32 && y1 - y0 == 32 && at >= from && at + tile <= std::min(limit, end)) {
                if (check && std::memcmp(check + at, enc + (at - from), tile))
                    for (u32 k = 0; k < tile; k += texel) differ += std::memcmp(check + at + k, enc + (at - from) + k, texel) != 0;
                std::memcpy(out + at, enc + (at - from), tile);
                continue;
            }
            for (u32 y = y0; y < y1; ++y)
                for (u32 x = x0; x < x1; ++x) {
                    const size_t t = size_t{X::tiled_offset_2d(x, y, r.pitch, log2b)} << log2b;
                    if (t + texel > limit) { ++skipped_limit; continue; }
                    if (t < from || t + texel > end) { ++skipped_range; continue; }
                    if (check) differ += std::memcmp(check + t, enc + (t - from), texel) != 0;
                    std::memcpy(out + t, enc + (t - from), texel);
                }
        }
    }
    // A store from this host thread, which the layer's protection does not see: noted.
    jsm::g_ram_write_log.note(out, limit);
    report_skips();
    return differ;
}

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

void xenos_renderer::complete(bool wait) {
    // Oldest first: the slots after the next one to be used, round the ring.
    for (u32 i = 0; i < in_flight_most; ++i) {
        in_flight &slot = slots[(next_slot + i) % in_flight_most];
        if (!slot.used) continue;
        // (A lost device's batches are retired as they are: their fences need never signal.)
        if (!wait && (!await_submitted(slot.handed, 0) || (vkGetFenceStatus(device, slot.fence) != VK_SUCCESS && !vk->device_lost.load(std::memory_order_relaxed)))) break;
        retire(slot);
    }
}

void xenos_renderer::take_back(u8 *ram, const u32 *pages, const u64 *serials, u32 count, bool *done, u64 &wait_for) {
    const std::lock_guard held(kept_lock);
    u32 worst = 0; // what keeps a page, the least passing first: 1 a partial copy, 2 not recorded, 3 an encode put off, 4 in flight
    u64 newest = 0;
    const u64 finished = finished_submission.load(std::memory_order_acquire);
    for (u32 n = 0; n < count; ++n) {
        const u32 at = pages[n];
        kept_copy *from = nullptr;
        kept_copy::page_state *state = nullptr;
        u32 base = 0;
        bool part = false;
        for (auto &[b, k] : kept_copies) {
            if (b >= at + 0x1000) break;
            if (u64{b} + k.size <= at) continue;
            auto &p = k.pages[(at >> 12) - (b >> 12)];
            // A copy that begins or ends inside the page: another may hold the rest, so the whole copies' release does it.
            part |= !p.taken && (b > at || u64{b} + k.size < u64{at} + 0x1000);
            if (!p.taken && (!state || p.serial > state->serial)) from = &k, state = &p, base = b;
        }
        const u32 why = part || !state || state->serial < serials[n] ? 1 : state->ready == kept_copy::NOT_READY ? 2 : state->ready > finished ? 3 : 0;
        take_counts[why].fetch_add(1, std::memory_order_relaxed);
        if (why == 3) newest = std::max(newest, state->ready);
        if (why) {
            const u32 kind = part ? 1 : why + 1;
            worst = worst ? std::min(worst, kind) : kind;
            continue;
        }
        vmaInvalidateAllocation(vk->allocator, from->bytes.allocation, at - base, 0x1000);
        std::memcpy(ram + at, static_cast<const u8 *>(from->bytes.mapped) + (at - base), 0x1000);
        jsm::g_ram_write_log.note(ram + at, 0x1000);
        for (auto &[b, k] : kept_copies)
            if (b < at + 0x1000 && u64{b} + k.size > at) k.pages[(at >> 12) - (b >> 12)].taken = true;
        done[n] = true;
    }
    wait_for = worst == 4 ? newest : worst == 3 ? X::renderer_port::TAKE_PUT_OFF : worst == 2 ? X::renderer_port::TAKE_UNRECORDED : 0;
}

bool xenos_renderer::wait_finished(u64 number, u32 most_us) const {
    // (Polled: the worker retires a batch after each job, and at once where it has none.)
    for (const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(most_us); finished_submission.load(std::memory_order_acquire) < number;) {
        if (std::chrono::steady_clock::now() > until) return false;
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    return true;
}

void xenos_renderer::complete_to(u64 number) {
    for (u32 i = 0; i < in_flight_most; ++i) {
        in_flight &slot = slots[(next_slot + i) % in_flight_most];
        if (!slot.used) continue;
        if (slot.number > number) break;
        retire(slot);
    }
}

bool xenos_renderer::release_kept(u32 begin, u32 end, u32 &out_begin, u32 &out_end, std::string &error) {
    out_begin = out_end = 0;
    // (Kept copies only: one a readback still writes into RAM goes by the retired-serial rule.)
    bool any = false;
    for (const auto &[base, m] : memories)
        if (m.kept && base < end && u64{base} + m.size > begin) any = true;
    if (!any) return true;
    // The newest batch that writes one of them done, then each copy there into RAM as it is (its bytes are the range's as
    // RAM holds them) and let go: its buffer once the batches in flight, whose draws may read it, have retired. Batches
    // after that one are not waited for (XBOX360_RELEASE_WAIT_ALL=1: every batch, as before 2026-12-15: Rise of the Tomb
    // Raider's CPU writes each frame's data over the last one's resolves, and waited ~35 ms a time, 50 times a second).
    // With encodes put off, every batch: they go in a submission of their own, in the next slot.
    static const bool wait_all = test_env("XBOX360_RELEASE_WAIT_ALL") && test_env("XBOX360_RELEASE_WAIT_ALL")[0] == '1';
    bool put_off = false;
    u64 writer = 0;
    for (const auto &[base, m] : memories)
        if (m.kept && base < end && u64{base} + m.size > begin) put_off |= !m.pending.empty(), writer = std::max(writer, m.writer);
    if (wait_all || put_off) complete(true);
    else complete_to(writer);
    if (put_off) {
        submit_drain();
        in_flight &slot = slots[next_slot];
        vkResetDescriptorPool(device, slot.pool, 0);
        VkCommandBuffer cb = vk->begin_oneshot();
        bool flushed = true;
        for (auto &[base, m] : memories)
            if (m.kept && base < end && u64{base} + m.size > begin) flushed &= flush_encodes(cb, slot.pool, slot.made, m, false);
        if (host_barriers) {
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        } else
            ++host_barriers_left;
        end_oneshot(cb);
        for (auto &b : slot.made.buffers) free_buffer(b);
        free_slices(slot.made);
        slot.made.buffers.clear();
        vkResetDescriptorPool(device, slot.pool, 0);
        if (!flushed && error.empty()) error = "xenos renderer: a kept resolve's put-off encode could not be recorded";
    }
    u64 lo = ~0ull, hi = 0;
    for (auto it = memories.begin(); it != memories.end();) {
        const u32 base = it->first;
        gpu_memory &m = it->second;
        if (!m.kept || !(base < end && u64{base} + m.size > begin)) {
            ++it;
            continue;
        }
        if (!memory || !memory->ram || u64{base} + m.size > memory->ram_size) {
            if (error.empty()) error = "xenos renderer: a kept resolve's range is outside RAM";
        } else {
            vmaInvalidateAllocation(vk->allocator, m.bytes.allocation, 0, VK_WHOLE_SIZE);
            X::check_renderer_store(base, base + m.size, m.recorded, "a kept resolve's release");
            // XBOX360_STORE_CHECK: the bytes it changes on pages not trapped as kept, where RAM's
            // bytes may be newer than the copy's (the CPU's, since the copy captured or read them back).
            static const bool store_check = test_env("XBOX360_STORE_CHECK") != nullptr;
            const auto page_taken = [&](u32 copy, u32 at) {
                const std::lock_guard held(kept_lock);
                const auto k = kept_copies.find(copy);
                return k != kept_copies.end() && k->second.pages[(at >> 12) - (copy >> 12)].taken;
            };
            if (store_check && memory->kept_page) {
                const u8 *from = static_cast<const u8 *>(m.bytes.mapped);
                u32 changed = 0, pages = 0, first = 0, trapped = 0;
                for (u32 at = base & ~0xfffu; at < base + m.size; at += 0x1000) {
                    const u32 b = std::max(at, base), e = std::min(at + 0x1000, base + m.size);
                    if (memory->kept_page(memory->context, at) || page_taken(base, at)) {
                        ++trapped;
                        continue;
                    }
                    u32 here = 0;
                    for (u32 i = b; i < e; ++i) here += memory->ram[i] != from[i - base];
                    if (here && !changed) first = at;
                    changed += here, pages += here != 0;
                }
                static std::atomic<u32> lines{0};
                if (changed && lines.fetch_add(1) < 200)
                    std::fprintf(stderr, "[xenos store check] a kept resolve's release into %08x-%08x changes %u bytes on %u untrapped pages "
                                         "(first %08x; %u pages trapped)\n", base, base + m.size, changed, pages, first, trapped);
            }
            // The pages the CPU has back (take_back) are RAM's: the rest, a run of pages at a time. Its record goes with it,
            // under the lock: a page is taken before this copy or not at all.
            const std::lock_guard held(kept_lock);
            const auto record = kept_copies.find(base);
            const auto has_back = [&](u32 page) {
                return record != kept_copies.end() && record->second.pages[page - (base >> 12)].taken;
            };
            const u32 last = static_cast<u32>((u64{base} + m.size - 1) >> 12);
            for (u32 page = base >> 12; page <= last;) {
                if (has_back(page)) {
                    ++page;
                    continue;
                }
                u32 to = page + 1;
                while (to <= last && !has_back(to)) ++to;
                const u32 b = std::max(page << 12, base), e = static_cast<u32>(std::min<u64>(u64{to} << 12, u64{base} + m.size));
                std::memcpy(memory->ram + b, static_cast<const u8 *>(m.bytes.mapped) + (b - base), e - b);
                jsm::g_ram_write_log.note(memory->ram + b, e - b);
                kept_bytes_released += e - b;
                page = to;
            }
            if (record != kept_copies.end()) kept_copies.erase(record);
            ++kept_released;
        }
        lo = std::min<u64>(lo, base), hi = std::max<u64>(hi, u64{base} + m.size);
        census_read(base, base + m.size, census_reads_release);
        // (The newest batch in flight holds it until it retires, after every one before it.)
        if (in_flight &newest = slots[(next_slot + in_flight_most - 1) % in_flight_most]; newest.used) newest.made.buffers.push_back(m.bytes), m.bytes = {};
        else free_buffer(m.bytes);
        it = memories.erase(it);
    }
    if (hi > lo) out_begin = static_cast<u32>(lo), out_end = static_cast<u32>(std::min<u64>(hi, 0xffffffffu));
    return error.empty();
}

bool xenos_renderer::watch_oldest() {
    for (u32 i = 0; i < in_flight_most; ++i)
        if (const in_flight &slot = slots[(next_slot + i) % in_flight_most]; slot.used) {
            if (await_submitted(slot.handed, 0)) fences->watch(device, slot.fence);
            return true;
        }
    return false;
}

void xenos_renderer::complete_within(u64 timeout_ns) {
    for (u32 i = 0; i < in_flight_most; ++i) {
        in_flight &slot = slots[(next_slot + i) % in_flight_most];
        if (!slot.used) continue;
        const auto t0 = job_times::clock::now();
        if (await_submitted(slot.handed, timeout_ns)) {
            const u64 gone = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(job_times::clock::now() - t0).count());
            vkWaitForFences(device, 1, &slot.fence, VK_TRUE, timeout_ns > gone ? timeout_ns - gone : 0);
        }
        if (times.on) times.waited += job_times::ms(t0, job_times::clock::now());
        break;
    }
    complete(false);
}
