// The device thread's turn, under the GPU's lock: the timeline's owed steps (the millisecond's tick,
// the display's events at the timeline's time), the ring's posted write pointer run, and a held ring
// polled where its poll is due on the host's clock (device_poll_ticks).
bool core::device_turn(u32 me) {
    const u64 now = std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire);
    const bool tick = gpu_tick_owed.exchange(false, std::memory_order_acq_rel);
    const bool display = !gpu_thread && now >= xenos_gpu.display_due;
    const bool poll = xenos_gpu.cp.held() && host_clock.counter() >= device_poll_at;
    if (!tick && !display && !poll && !xenos_gpu.cp.has_posted()) return true;
    char why[200];
    bool ok = true;
    // A long turn (XBOX360_HITCH_MS on): the device thread's timeline stands still through it, so it is
    // logged with what it did (taking the GPU's lock; the tick, display, ring run and poll) and its
    // time in the renderer's hooks (settles, hand-overs, writes after).
    const u64 turn_start = host_clock.counter();
    u64 hooks_before[3];
    for (u32 k = 0; k < 3; ++k) hooks_before[k] = xenos_gpu.cp.renderer_call_ticks[k].load(std::memory_order_relaxed);
    u64 locked_at = 0, steps_at = 0, run_at = 0, run_end = 0;
    struct turn_log {
        core &m;
        const u64 &start, &locked, &steps, &run, &run_end;
        const u64 (&hooks)[3];
        bool tick, display, poll;
        ~turn_log() {
            if (!m.hitch_ns || !m.real_time) return;
            const u64 end = m.host_clock.counter();
            const double hz = static_cast<double>(m.host_clock.counter_hz);
            const double ms = static_cast<double>(end - start) / hz * 1e3;
            if (ms < 20.0 || m.hitch_lines >= 2000) return;
            ++m.hitch_lines;
            const auto part = [&](u64 a, u64 b) { return a && b >= a ? static_cast<double>(b - a) / hz * 1e3 : 0.0; };
            double hook[3];
            for (u32 k = 0; k < 3; ++k)
                hook[k] = static_cast<double>(m.xenos_gpu.cp.renderer_call_ticks[k].load(std::memory_order_relaxed) - hooks[k]) / hz * 1e3;
            char stamp[16];
            wall_stamp(stamp);
            std::fprintf(stderr, "[xbox360 hitch] %s frame %llu: a device turn took %.0f ms (%s%s%s): the GPU's lock %.0f ms, tick and display "
                                 "%.0f ms, ring run %.0f ms; in the renderer's hooks: settles %.0f ms, hand-overs %.0f ms, writes after %.0f ms\n",
                         stamp, static_cast<unsigned long long>(m.frames), ms, tick ? "tick " : "", display ? "display " : "", poll ? "poll" : "",
                         part(start, locked), part(locked, steps), part(run, run_end), hook[0], hook[1], hook[2]);
        }
    } log_turn{*this, turn_start, locked_at, steps_at, run_at, run_end, hooks_before, tick, display, poll};
    {
        // Taken only where it is free: another thread holding it (a guest thread putting a resolve
        // kept on the GPU into RAM waits for the renderer under it, settle_kept_now) had stood the
        // timeline still with it, the machine's clock, audio and interrupts (Tomb Raider's storm:
        // 73-90 ms turns). The turn's GPU work is left owed and tried again within a poll's time.
        const gpu_guard held(*this, gpu_guard::try_t{});
        if (threaded && !held.locked) {
            if (tick) gpu_tick_owed.store(true, std::memory_order_release);
            device_lock_busy.fetch_add(1, std::memory_order_relaxed);
            device_retry_soon = true;
            return true;
        }
        locked_at = host_clock.counter();
        bool tried = false;
        if (tick || display) {
            free_where[me].store(13, std::memory_order_relaxed);
            device_steps.fetch_add(1, std::memory_order_relaxed);
            // The tick looks at the display's events and tries a held ring again.
            if (tick) {
                ok = gpu_thread ? xenos_gpu.cp.retry(why, sizeof why) : xenos_gpu.tick(now, why, sizeof why);
                tried = true;
            }
            if (ok && !gpu_thread && now >= xenos_gpu.display_due) ok = xenos_gpu.display_events(now, why, sizeof why);
        }
        steps_at = host_clock.counter();
        if (ok && xenos_gpu.cp.has_posted()) {
            free_where[me].store(12, std::memory_order_relaxed);
            device_runs.fetch_add(1, std::memory_order_relaxed);
            if (!gpu_thread) xenos_gpu.clock = now;
            run_at = host_clock.counter();
            ok = xenos_gpu.cp.run_posted(why, sizeof why);
            run_end = host_clock.counter();
            tried = true;
        }
        if (ok && poll && !tried && xenos_gpu.cp.held()) {
            free_where[me].store(14, std::memory_order_relaxed);
            device_polls.fetch_add(1, std::memory_order_relaxed);
            ok = xenos_gpu.poll(now, why, sizeof why);
        }
        // A held ring's next look: after an eighth of the time it has been held, 20 us (device_poll_ticks) to 100. (Every 20 us, Far
        // Cry 3's went to sleep and woke some 11000 times a second.)
        if (xenos_gpu.cp.held()) {
            const u64 at = host_clock.counter(), place = xenos_gpu.cp.held_at();
            if (place != device_held_at || !device_held_since) device_held_at = place, device_held_since = at;
            device_poll_at = at + std::clamp((at - device_held_since) / 8, device_poll_ticks, device_poll_ticks * 5);
        } else device_held_since = 0;
    }
    if (!ok) {
        {
            const machine_guard guard(*this);
            cpu().stop("%s", why);
        }
        free_wake(0);
    }
    return ok;
}
