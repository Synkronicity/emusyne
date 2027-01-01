// A gap between the game's pictures of XBOX360_HITCH_MS or more, logged at the end of the display's frame the next came in: its
// wall-clock time and its length, from switch to switch by the host's clock. (Not from frame end to frame end: a game that
// switches just after the vertical blank would seem to come a refresh late, then a refresh early, with no picture late.) Then what
// was done from the frame's end after the picture before to this one's, whole refreshes: the machine's time, each thread's share of
// it running guest code and its speed (cycles emulated, asleep at 3.2 GHz), the time waiting idle or dropped behind the clock, and
// the render worker's time drawing, jobs, and hand-overs' waits for room in its queue.
void core::rt_hitch(u64 now) {
    const u64 at = switch_at.load(std::memory_order_acquire);
    const u64 fronts = xenos_gpu.cp.front_resolves.load(std::memory_order_relaxed);
    const bool switched = at != hitch_switch;
    // A resolve into the surface shown is a picture only where no switch has come for a second.
    const bool resolved = !switched && fronts != hitch_fronts && (!at || (now > at && now - at > host_clock.counter_hz));
    if (!switched && !resolved) {
        // A stall that goes on: said every 5 s, so a hang shows before (or without) the next picture.
        const u64 seconds = hitch_counter && now > hitch_at ? (now - hitch_at) / host_clock.counter_hz : 0;
        if (seconds >= 5 && seconds / 5 > hitch_still && hitch_lines < 2000) {
            hitch_still = seconds / 5;
            ++hitch_lines;
            char stamp[16];
            wall_stamp(stamp);
            std::fprintf(stderr, "[xbox360 hitch] %s frame %llu: still no picture after %llu s\n", stamp,
                         static_cast<unsigned long long>(frames), static_cast<unsigned long long>(seconds));
            stall_report(now);
        }
        return;
    }
    hitch_still = 0;
    u64 busy = 0, jobs = 0, queue = 0;
    if (xenos_gpu.cp.renderer.times) xenos_gpu.cp.renderer.times(xenos_gpu.cp.renderer.context, busy, jobs, queue);
    const u64 gpu = xenos_gpu.cp.renderer.gpu_busy ? xenos_gpu.cp.renderer.gpu_busy(xenos_gpu.cp.renderer.context) : 0;
    const u64 ring = xenos_gpu.cp.run_ticks.load(std::memory_order_relaxed), ring_wait = xenos_gpu.cp.renderer_ticks.load(std::memory_order_relaxed);
    const double hz = static_cast<double>(host_clock.counter_hz);
    const u64 came = switched ? at : now;
    // (Taken only with its switch: one that comes between the two reads is said a frame later, not lost.)
    const u64 longest = switch_gap.exchange(0, std::memory_order_relaxed);
    const u64 ticks = switched && !hitch_by_front ? longest : came > hitch_at ? came - hitch_at : 0;
    const u64 gap = hitch_counter ? static_cast<u64>(static_cast<double>(ticks) / hz * 1e9) : 0;
    // XBOX360_HITCH_FROM=frame: none before it, and 20,000 lines in place of 2,000.
    static const u64 hitch_from = test_env("XBOX360_HITCH_FROM") ? std::strtoull(test_env("XBOX360_HITCH_FROM"), nullptr, 0) : 0;
    if (hitch_counter && gap >= hitch_ns && frames >= hitch_from && hitch_lines < (hitch_from ? 20000u : 2000u)) {
        ++hitch_lines;
        char stamp[16];
        wall_stamp(stamp);
        const double wall = static_cast<double>(now - hitch_counter) / hz;
        std::fprintf(stderr, "[xbox360 hitch] %s frame %llu: no picture for %.0f ms%s; in the %.0f ms of whole frames: machine %.0f ms, idle %.0f ms; render %.0f ms "
                             "busy, %llu jobs, %.0f ms queue waits, ring put off %llu times; threads busy/GHz",
                     stamp, static_cast<unsigned long long>(frames), static_cast<double>(gap) / 1e6, switched ? "" : " (by the frames' ends)", wall * 1e3, static_cast<double>(machine_cycles - hitch_machine) / 3.2e6,
                     static_cast<double>(rt_wait_ticks - hitch_wait) / hz * 1e3,
                     static_cast<double>(busy - hitch_render_busy) / 1e6, static_cast<unsigned long long>(jobs - hitch_render_jobs),
                     static_cast<double>(queue - hitch_render_queue) / 1e6,
                     static_cast<unsigned long long>(xenos_gpu.cp.backlog_holds.load(std::memory_order_relaxed) - hitch_holds));
        for (u32 t = 0; t < THREADS; ++t)
            std::fprintf(stderr, " t%u %.0f%%/%.1f", t,
                         100.0 * static_cast<double>(perf_run_ticks[t].load(std::memory_order_relaxed) - hitch_run[t]) / hz / std::max(wall, 1e-9),
                         PPC::jit::cycle_tally ? static_cast<double>(rt_tally(t, now) - hitch_cycles[t]) / std::max(wall, 1e-9) / 1e9 : 0.0);
        std::fprintf(stderr, "; GPU %.0f ms, ring %.0f ms (%.0f waiting for the renderer); %llu draws, the picture before %llu, %llu of a scene in a row; %.0f ms compiling guest code (%.0f of them blocks at their first run), %llu memory faults (%llu pages mapped)\n", static_cast<double>(gpu - hitch_gpu) / 1e6,
                     static_cast<double>(ring - hitch_ring) / hz * 1e3, static_cast<double>(ring_wait - hitch_ring_wait) / hz * 1e3,
                     static_cast<unsigned long long>(xenos_gpu.cp.draws_done.load(std::memory_order_relaxed) - hitch_draws), static_cast<unsigned long long>(hitch_draws_before),
                     static_cast<unsigned long long>(hitch_scene_run), static_cast<double>(ci.compile_ns.load(std::memory_order_relaxed) - hitch_compile) / 1e6,
                     static_cast<double>(ci.build_ns.load(std::memory_order_relaxed) - hitch_build) / 1e6,
                     static_cast<unsigned long long>(PPC::host_mmu::counters().faults - hitch_faults),
                     static_cast<unsigned long long>(PPC::host_mmu::counters().read_maps + PPC::host_mmu::counters().write_maps - hitch_maps));
    }
    {
        const u64 draws = xenos_gpu.cp.draws_done.load(std::memory_order_relaxed);
        hitch_scene_run = hitch_draws_before >= 150 ? hitch_scene_run + 1 : 0; // (the pictures before the one that ends here)
        hitch_compile = ci.compile_ns.load(std::memory_order_relaxed);
        hitch_build = ci.build_ns.load(std::memory_order_relaxed);
        const auto mmu = PPC::host_mmu::counters();
        hitch_faults = mmu.faults, hitch_maps = mmu.read_maps + mmu.write_maps;
        hitch_draws_before = draws - hitch_draws, hitch_draws = draws;
    }
    hitch_gpu = gpu;
    hitch_ring = ring;
    hitch_ring_wait = ring_wait;
    hitch_counter = now;
    hitch_at = came;
    hitch_switch = at;
    hitch_fronts = fronts;
    hitch_by_front = !switched;
    hitch_machine = machine_cycles;
    hitch_wait = rt_wait_ticks;
    hitch_render_busy = busy;
    hitch_render_jobs = jobs;
    hitch_render_queue = queue;
    hitch_holds = xenos_gpu.cp.backlog_holds.load(std::memory_order_relaxed);
    for (u32 t = 0; t < THREADS; ++t) {
        hitch_run[t] = perf_run_ticks[t].load(std::memory_order_relaxed);
        if (PPC::jit::cycle_tally) hitch_cycles[t] = rt_tally(t, now);
    }
}
