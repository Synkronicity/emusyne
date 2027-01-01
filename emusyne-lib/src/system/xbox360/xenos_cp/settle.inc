bool core::land_pending(u32 address, u32 bytes, const char *reason, char *why, size_t why_size) {
    if (pending.empty() || !bytes) return true;
    const u64 b = address & 0x1ffffffcu, e = b + bytes;
    if (!pending.covers(b, e)) return true; // nothing pending there
    // (Nor where all that reaches in is kept and its pages there are RAM's again: each draw's constants, in Red Dead Redemption.)
    if ((!pending.any_unkept() || b >= pending.unkept_to() || e <= pending.unkept_from()) && !any_page_kept(b, e)) return true;
    const auto over = [&](const pending_list::slim &p) { return b < p.end && e > p.begin; };
    // The entries reaching in: the list's answer for the range (all of them where it lists only some).
    const auto reaching = [&](auto &&each) {
        const auto &slim = pending.slims();
        const pending_list::answer here = pending.about(static_cast<u32>(b), bytes);
        const size_t n = here.over_more ? slim.size() : here.over_n;
        for (size_t k = 0; k < n; ++k)
            if (const size_t i = here.over_more ? k : here.over[k]; over(slim[i]) && !each(i, slim[i])) return;
    };
    bool unkept_over = false;
    reaching([&](size_t, const pending_list::slim &p) {
        unkept_over |= !p.kept;
        return !unkept_over;
    });
    if (renderer.retired_serial && unkept_over) {
        const u64 retired = renderer.retired_serial(renderer.context);
        pending.erase_if([&](const pending_surface &p) { return p.serial && p.serial <= retired && !p.kept; });
        retired_seen = std::max(retired_seen, retired);
        constants_landed(retired);
    }
    bool wait = false, kept = false;
    reaching([&](size_t i, const pending_list::slim &p) { // (as the list is now, the retired gone)
        if (p.kept) {
            kept |= any_page_kept(std::max<u64>(b, p.begin), std::min<u64>(e, p.end));
            return true;
        }
        wait = true;
        if (const u64 exporter = pending[i].exporter;
            p.exported && std::find(exports_read_here.begin(), exports_read_here.end(), exporter) == exports_read_here.end())
            exports_read_here.push_back(exporter);
        return true;
    });
    if (kept && !release_kept(static_cast<u32>(b) & ~0xfffu, static_cast<u32>(std::min<u64>((e + 0xfff) & ~u64{0xfff}, 0xffffffffu)), why, why_size, 4)) return false;
    return !wait || settle_pending(reason, why, why_size);
}

bool core::settle_pending(const char *reason, char *why, size_t why_size) {
    if (!jobs_unsettled) return true;
    deferred_writes.clear();
    deferred_overflow = false;
    // The resolves and query writes still being recorded go first.
    if (batch_resolves || zpd_unhanded) flush_batch(2);
    if (draw_trace && tracing.load(std::memory_order_relaxed)) std::fprintf(stderr, "[xenos cp] waits for the renderer: %s\n", reason);
    jobs_unsettled = renderer_writes_later = false;
    // (Resolves kept on the GPU stay pending: their bytes go into RAM only when something else
    // reaches them, release_kept.)
    pending.erase_if([](const pending_surface &p) { return !p.kept; });
    u64 t0, t1;
    t0 = emu_rdtsc();
    const bool ok = renderer.settle(renderer.context, pending_job, port.ram, port.ram_size, why, why_size);
    t1 = emu_rdtsc();
    renderer_ticks.fetch_add(t1 - t0, std::memory_order_relaxed);
    renderer_calls[0].fetch_add(1, std::memory_order_relaxed);
    renderer_call_ticks[0].fetch_add(t1 - t0, std::memory_order_relaxed);
    static const bool count_reasons = test_env("XBOX360_WAIT_REASONS") != nullptr;
    if (count_reasons) {
        const std::lock_guard held(wait_reasons_lock);
        wait_reason &r = wait_reasons[reason_kind(reason)];
        ++r.count;
        r.ticks += t1 - t0;
    }
    // Everything handed over is done: the writes and interrupts that waited for it made and raised.
    constants_landed(~0ull);
    if (ok) apply_late_writes(true);
    return ok && (late_interrupts.empty() || raise_late(why, why_size));
}
