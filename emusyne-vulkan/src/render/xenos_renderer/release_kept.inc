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
