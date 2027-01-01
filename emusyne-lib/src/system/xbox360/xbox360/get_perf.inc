void core::smt_mark(u32 t, bool running, u64 now) {
    smt_running[t] = running;
    smt_core &k = smt[t / 2];
    const std::lock_guard held(k.lock);
    if (k.both_since && now > k.both_since) k.both_ticks += now - k.both_since;
    k.running[t & 1] = running;
    k.both_since = k.running[0] && k.running[1] ? now : 0;
}

u64 core::smt_both(u32 core_index, u64 now) {
    smt_core &k = smt[core_index];
    const std::lock_guard held(k.lock);
    return k.both_ticks + (k.both_since && now > k.both_since ? now - k.both_since : 0);
}

// The on-screen stats (perf_report): the game's pictures, a flip or a resolve into the buffer on
// screen; free running with the cycle tally, each thread's cycles (rt_tally: asleep credited at
// 3.2 GHz) and its capacity, 3.2 GHz of wall time less 1.6 GHz of its core's time with both its
// threads running.
bool core::get_perf(perf_report &out) {
    out = {};
    out.picture_counts = 2;
    out.pictures[0] = perf_flips.load(std::memory_order_relaxed);
    out.pictures[1] = xenos_gpu.cp.front_resolves.load(std::memory_order_relaxed);
    out.frame_seq = shown_seq.load(std::memory_order_acquire);
    for (u32 i = 0; i < perf_report::FRAME_RING; ++i) out.frame_ms[i] = std::bit_cast<float>(shown_ms[i].load(std::memory_order_relaxed));
    if (host_clock.counter_hz) {
        const auto part = [&](const char *name, u64 ns) { out.host_part[out.host_parts++] = {name, ns}; };
        const auto ns_of = [&](u64 ticks) { return static_cast<u64>(static_cast<double>(ticks) / static_cast<double>(host_clock.counter_hz) * 1e9); };
        static constexpr const char *THREAD[THREADS] = {"t0", "t1", "t2", "t3", "t4", "t5"};
        for (u32 t = 0; t < THREADS; ++t) part(THREAD[t], ns_of(perf_run_ticks[t].load(std::memory_order_relaxed)));
        const u64 ring = xenos_gpu.cp.run_ticks.load(std::memory_order_relaxed), waits = xenos_gpu.cp.renderer_ticks.load(std::memory_order_relaxed);
        part("commands", ns_of(ring - std::min(ring, waits)));
        const auto &port = xenos_gpu.cp.renderer;
        u64 busy = 0, jobs = 0, queue = 0;
        if (port.times) port.times(port.context, busy, jobs, queue), part("render", busy);
        // (Counted only where asked for, XBOX360_RENDER_TIMES: else 0, which would read as an idle GPU.)
        if (const u64 gpu = port.gpu_busy ? port.gpu_busy(port.context) : 0) part("GPU", gpu);
    }
    if (!PPC::jit::cycle_tally || !free_running.load(std::memory_order_acquire) || !host_clock.counter_hz) return true;
    const u64 now = host_clock.counter(), hz = host_clock.counter_hz;
    const auto cycles_in = [&](u64 ticks, u64 rate) {
        return static_cast<u64>(static_cast<unsigned __int128>(ticks) * rate / hz);
    };
    const u64 whole = cycles_in(now, 3'200'000'000ull);
    out.threads = THREADS;
    for (u32 t = 0; t < THREADS; ++t) {
        out.thread[t].cycles = rt_tally(t, now);
        out.thread[t].capacity = whole - cycles_in(smt_both(t / 2, now), 1'600'000'000ull);
    }
    return true;
}
