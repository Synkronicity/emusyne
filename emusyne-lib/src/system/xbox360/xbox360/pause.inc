// The frontend runs the machine again after a pause (or a menu): its next frame anchors the
// real-time clock again, so the time it stood still is not caught up. The play, not the pause:
// the GUI sends pause() just before it stops its emulation thread, which may still start one more
// frame (it would take the mark, and the real pause after it would count); play() comes while the
// thread is stopped, so its mark is for the gap just ended. Only a flag here (the frontend's thread).
void core::play() {
    pause_asked.store(false, std::memory_order_release);
    rt_resumed.store(true, std::memory_order_release);
}

// From the frontend's thread: the machine held now (threads 1-5; thread 0 and the device thread stop at the
// frame's end), and again at a frame's end while the pause lasts (run_free).
void core::pause() {
    pause_asked.store(true, std::memory_order_release);
    begin_hold();
}

void core::begin_hold() {
    const std::lock_guard guard(hold_lock);
    if (!free_running.load(std::memory_order_acquire) || free_hold.load(std::memory_order_relaxed)) return;
    // Three cores: thread 0's core runs only inside frames, which stop with the pause (its two threads held so); the other two
    // cores hold their threads at their next turn (core_hold).
    held_threads.store(!core_mode ? 0u : shares_core(0) ? 3u : 1u, std::memory_order_relaxed);
    hold_began = std::chrono::steady_clock::now();
    hold_frame = std::atomic_ref<u64>(frames).load(std::memory_order_relaxed);
    free_hold.store(true, std::memory_order_seq_cst);
    // A running thread kicked out of its chain (it looks at the hold between chunks), a sleeping one rung.
    for (u32 t = 1; t < THREADS; ++t) free_wake(t);
    std::fprintf(stderr, "[xbox360] paused at frame %llu (%llu machine cycles): the six threads held\n",
                 static_cast<unsigned long long>(hold_frame),
                 static_cast<unsigned long long>(std::atomic_ref<u64>(machine_cycles).load(std::memory_order_relaxed)));
}

// Each thread's time base against the machine's (the shared one, at the timeline's time): ahead by what it read past the
// machine's time (a live read between the timeline's steps: well under a millisecond). At a pause's end, before any
// thread runs: a thread far ahead had read the time on through the pause.
void core::log_time_bases(const char *when) {
    char line[256];
    int used = std::snprintf(line, sizeof line, "[xbox360] %s: the threads' time bases ahead of the machine's:", when);
    for (u32 t = 0; t < THREADS && used > 0 && used < static_cast<int>(sizeof line); ++t) {
        const u64 shared = std::atomic_ref<u64>(threads[t].shared->tb).load(std::memory_order_relaxed);
        const double ahead_ms = static_cast<double>(static_cast<i64>(threads[t].tb_seen - shared)) * 64.0 / 3.2e6;
        used += std::snprintf(line + used, sizeof line - used, " t%u %.2f ms", t, ahead_ms);
    }
    std::fprintf(stderr, "%s\n", line);
}

void core::end_hold() {
    const std::lock_guard guard(hold_lock);
    if (!free_hold.load(std::memory_order_relaxed)) return;
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - hold_began).count();
    const u32 held = held_threads.load(std::memory_order_acquire);
    log_time_bases("play");
    free_hold.store(false, std::memory_order_seq_cst);
    for (u32 t = 1; t < THREADS; ++t) free_wake(t);
    // The pause is not a gap between pictures.
    const u64 paused = static_cast<u64>(seconds * static_cast<double>(host_clock.counter_hz));
    if (hitch_counter) hitch_counter += paused, hitch_at += paused;
    if (hitch_switch) hitch_switch += paused;
    if (switch_at.load(std::memory_order_relaxed)) switch_at.fetch_add(paused, std::memory_order_relaxed);
    hitch_still = 0;
    std::fprintf(stderr, "[xbox360] play after %.1f s paused at frame %llu\n", seconds, static_cast<unsigned long long>(hold_frame));
    for (u32 t = 1; t < THREADS; ++t) {
        if (held >> t & 1) continue;
        PPC::core &c = threads[t];
        std::fprintf(stderr, "[xbox360] paused: thread %u was never held (where %u, pc %08llx, suspended %d, asleep %d)\n", t,
                     free_where[t].load(std::memory_order_relaxed), static_cast<unsigned long long>(c.regs.pc & 0xffffffff),
                     std::atomic_ref<bool>(c.suspended).load(std::memory_order_relaxed) ? 1 : 0,
                     free_bells[t].sleeping.load(std::memory_order_relaxed) ? 1 : 0);
    }
}

// A thread that sees the hold: noted once, its timer disarmed (its decrementer counts time base ticks, which stand
// still with the machine); armed again when the hold ends (the worker loop, on this thread's own vCPU).
void core::hold_here(u32 t) {
    if (held_threads.load(std::memory_order_relaxed) >> t & 1) return;
    held_threads.fetch_or(1u << t, std::memory_order_acq_rel);
    free_where[t].store(12, std::memory_order_relaxed);
    if (g_cpu_workers.start && timer_at[t]) {
        host_clock.disarm();
        timer_at[t] = 0;
    }
    dec_armed[t] = ~0ull;
}
