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
