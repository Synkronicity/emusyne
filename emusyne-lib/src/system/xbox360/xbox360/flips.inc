bool core::pictures_at_flip() const {
    static const bool off = (test_env("XBOX360_FLIP_PICTURES") && test_env("XBOX360_FLIP_PICTURES")[0] == '0') ||
                            test_env("XBOX360_CPU_SCAN_OUT") || test_env("XBOX360_NO_SCAN_OUT");
    const auto &r = xenos_gpu.cp.renderer;
    return !off && real_time && r.present && r.show && free_running.load(std::memory_order_acquire);
}

// The scan-out of a surface as the renderer composes it. False where there is none, or of a depth not drawn.
bool core::picture_request(const GPU::core::surface &s, XENOS::present_request &r) const {
    if (!s.width || !s.height || !s.pitch || (s.control & 3) != 2) return false;
    u32 w = s.out_width, h = s.out_height;
    if (w < 320 || h < 240) w = s.width, h = s.height;
    w = std::min(w, MAX_PICTURE_WIDTH), h = std::min(h, MAX_PICTURE_HEIGHT);
    r.frame = frames;
    r.address = s.address & (RAM_SIZE - 1);
    r.pitch = s.pitch;
    r.x = s.x, r.y = s.y, r.width = s.width, r.height = s.height;
    r.view_x = s.view_x, r.view_y = s.view_y;
    r.in_ram = !kept_any(r.address, static_cast<u32>(std::min<u64>(u64{(s.pitch + 31) & ~31u} * ((s.y + s.height + 31) & ~31u) * 4, RAM_SIZE)));
    r.h_ratio = r.v_ratio = 0;
    if (s.scaled && s.h_ratio && s.v_ratio) r.h_ratio = static_cast<float>(s.h_ratio / 16777216.0), r.v_ratio = static_cast<float>(s.v_ratio / 16777216.0);
    r.out_width = w, r.out_height = h;
    // The picture: the active area less the borders (none where they leave no picture); black round it.
    r.pic_x = r.pic_y = 0, r.pic_w = w, r.pic_h = h;
    if (s.border_left + s.border_right < w && s.border_top + s.border_bottom < h) {
        r.pic_x = s.border_left, r.pic_y = s.border_top;
        r.pic_w = w - s.border_left - s.border_right, r.pic_h = h - s.border_top - s.border_bottom;
    }
    r.format = ((s.control >> 8) & 7) == 1 ? 1u : 0u;
    xenos_gpu.lut_copy(r.lut);
    return true;
}

// Whether its picture is still what the surface holds: every page the renderer's copy's, none written since.
bool core::swap_current(const swap_surface &s) const {
    if (!s.ticket || !s.bytes || u64{s.address} + s.bytes > RAM_SIZE) return false;
    for (u32 page = s.address >> 12; page <= (s.address + s.bytes - 1) >> 12; ++page)
        if (!((kept_bits[page >> 6].load(std::memory_order_acquire) >> (page & 63)) & 1) || kept_serials[page].load(std::memory_order_relaxed) > s.serial)
            return false;
    return true;
}

u64 core::steady_at(u64 machine) const {
    const u64 now = rt_machine_at(host_clock.counter());
    const i64 at = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    return static_cast<u64>(std::max<i64>(at + static_cast<i64>(machine - now) * 5 / 16, 1));
}

void core::flipped(XENOS::present_request &r, bool by_guest) {
    const u64 now = rt_machine_at(host_clock.counter());
    const u64 at = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    flip_at.store(at, std::memory_order_relaxed);
    r.flips = flips.fetch_add(1, std::memory_order_acq_rel) + 1;
    xenos_gpu.cp.flips.store(r.flips, std::memory_order_release);
    r.flip_at = at;
    flip_catcher::field f{now, now, now};
    const bool shown = xenos_gpu.field_at(now, f);
    const u64 soft = f.start;
    u64 due = std::max(soft, now);
    static const bool by_field = !(test_env("XBOX360_FLIP_CATCHER") && test_env("XBOX360_FLIP_CATCHER")[0] == '0');
    if (by_field && shown && pictures_at_flip()) {
        // The vertical blank's handler: a guest thread's flip inside an interrupt, or before that blank is acknowledged.
        const bool handler = by_guest && tls_cpu && (xenos_gpu.vblank_pending() || iic.blocks[tls_cpu->regs.pir].in_service_count);
        const std::lock_guard held(catcher_lock);
        const u64 buffer = catcher.buffer;
        due = catcher.flip(now, f, handler, display_follows.load(std::memory_order_relaxed));
        if (catcher.buffer > buffer)
            std::fprintf(stderr, "[xbox360 video] the game's flips come %.2f ms after scanout starts: its pictures are now due %.0f ms after it\n",
                         static_cast<double>(now - f.start) / flip_catcher::MILLISECOND, static_cast<double>(catcher.buffer) / flip_catcher::MILLISECOND);
        else if (catcher.buffer < buffer)
            std::fprintf(stderr, "[xbox360 video] the game's flips no longer come from its vertical blank's handler: pictures due as scanout starts again\n");
    }
    r.due = at + (due - now) * 5 / 16;
    if (soft < now) {
        flips_by[2].fetch_add(1, std::memory_order_relaxed);
        for (u64 was = flip_latest.load(std::memory_order_relaxed); now - soft > was && !flip_latest.compare_exchange_weak(was, now - soft, std::memory_order_relaxed);) {}
    } else flips_by[now - std::min<u64>(now, xenos_gpu.vblank_at) > 640'000].fetch_add(1, std::memory_order_relaxed);
}

// On the command processor's thread, a kept resolve recorded: true where it finishes the picture of one of the game's
// display buffers (its first and last rows both written since the last one composed: a picture made in tiles takes several).
bool core::swap_resolved(u32 begin, u32 end, u64 serial) {
    if (!pictures_at_flip()) {
        if (XENOS::present_request r{}; (begin & 0x1ffff000u) == xenos_gpu.cp.front_address.load(std::memory_order_relaxed)) flipped(r); // counted alone
        return false;
    }
    const std::lock_guard held(swaps_lock);
    for (auto &s : swaps) {
        if (!s.bytes || begin >= s.address + s.bytes || end <= s.address || u64{s.address} + s.bytes > RAM_SIZE) continue;
        const u32 first = s.address >> 12, last = s.tail >> 12;
        if (kept_serials[first].load(std::memory_order_relaxed) <= s.serial || kept_serials[last].load(std::memory_order_relaxed) <= s.serial) continue;
        GPU::core::surface out{};
        if (!xenos_gpu.scanout(out)) return false;
        const u32 front = out.address & (RAM_SIZE - 1);
        out.address = s.address;
        if (!picture_request(out, s.r)) return false;
        s.serial = serial;
        s.ticket = ++tickets;
        swap_next = s.r;
        swap_next.ticket = s.ticket;
        swap_next.hold = front != s.address;
        return true;
    }
    return false;
}

void core::swap_compose() {
    // Into the surface shown: that is the flip.
    if (!swap_next.hold) flipped(swap_next), note_flip(swap_next.address, true, true), shown_held.fetch_add(1, std::memory_order_relaxed);
    const auto &r = xenos_gpu.cp.renderer;
    if (r.present(r.context, swap_next) != XENOS::present_result::queued) {
        const std::lock_guard held(swaps_lock);
        for (auto &s : swaps)
            if (s.ticket == swap_next.ticket) s.ticket = 0;
    }
}

// The primary surface's address written (by a guest thread, its vertical blank's handler, or by the command processor), or
// (`resolve`) a resolve into the surface shown, counted already. No wait here for the GPU, its lock or the render worker.
void core::note_flip(u32 address, bool changed, bool resolve) {
    static const std::array<u64, 2> log = [] {
        unsigned long long from = 1, to = 0;
        if (const char *e = test_env("XBOX360_FLIP_LOG")) std::sscanf(e, "%llu,%llu", &from, &to);
        return std::array<u64, 2>{from, to};
    }();
    if (frames >= log[0] && frames <= log[1]) {
        const u64 now = rt_machine_at(host_clock.counter()), blank = xenos_gpu.vblank_at;
        std::fprintf(stderr, "[flip] frame %llu: %s %08x%s by %s%d, %.2f ms after the vertical blank\n", static_cast<unsigned long long>(frames),
                     resolve ? "a resolve into the surface shown" : "surface", address, changed || resolve ? "" : " (the same)", tls_cpu ? "thread " : "the GPU ",
                     tls_cpu ? static_cast<int>(tls_cpu->regs.pir) : 0, (static_cast<double>(now) - static_cast<double>(blank)) / 3.2e6);
    }
    // The gap from the switch before, for rt_hitch (which looks at the display's frame ends alone).
    if ((changed || resolve) && real_time && hitch_ns) {
        const u64 at = host_clock.counter(), before = switch_at.exchange(at, std::memory_order_acq_rel);
        if (before && at > before)
            for (u64 had = switch_gap.load(std::memory_order_relaxed); had < at - before && !switch_gap.compare_exchange_weak(had, at - before, std::memory_order_relaxed);) {}
    }
    // XBOX360_FLIP_TIMES=1: each picture's flip by the host's counter (the vCPU sampler's clock, mach_absolute_time on macOS).
    static const bool flip_times = test_env("XBOX360_FLIP_TIMES") != nullptr;
    if (flip_times && (changed || resolve))
        std::fprintf(stderr, "[flip at] %llu frame %llu\n", static_cast<unsigned long long>(host_clock.counter()), static_cast<unsigned long long>(frames));
    if (resolve || !changed) return;
    xenos_gpu.cp.front_address.store(address & 0x1ffff000u, std::memory_order_relaxed);
    XENOS::present_request r{};
    flipped(r);
    if (!pictures_at_flip()) return;
    GPU::core::surface s{};
    if (!xenos_gpu.scanout(s) || !picture_request(s, r)) return;
    u64 ticket = 0;
    {
        const std::lock_guard held(swaps_lock);
        auto it = std::find_if(swaps.begin(), swaps.end(), [&](const swap_surface &k) { return k.bytes && k.address == r.address; });
        const u32 row = ((s.pitch + 31) & ~31u) * 32 * 4, rows = (s.y + s.height + 31) / 32;
        if (it == swaps.end()) {
            it = std::min_element(swaps.begin(), swaps.end(), [](const swap_surface &a, const swap_surface &b) { return a.used < b.used; });
            *it = {};
        }
        if (it->bytes != row * rows) it->ticket = 0;
        it->address = r.address, it->bytes = row * rows, it->tail = r.address + row * (rows - 1);
        it->used = ++swaps_used;
        if (it->r.same_picture(r) && swap_current(*it)) ticket = it->ticket;
        else it->ticket = 0;
    }
    const auto &port = xenos_gpu.cp.renderer;
    if (ticket && port.show(port.context, ticket, r.flips, r.flip_at, r.due, r.frame)) {
        shown_held.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // Not composed, or not what the surface holds now: composed here, on a thread that may wait for room in the queue.
    shown_composed.fetch_add(1, std::memory_order_relaxed);
    submit_shared([this, r] { xenos_gpu.cp.renderer.present(xenos_gpu.cp.renderer.context, r); });
}
