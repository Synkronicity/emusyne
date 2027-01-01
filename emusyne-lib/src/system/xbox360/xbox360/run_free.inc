// The blocks the cached interpreter dropped are freed once every thread inside a block when they
// were counted has left it (its free_seq moved on); the machine thread is outside one here.
void core::free_collect() {
    // With a compile thread the freeing is that thread's, and this one never waits for the interpreter's lock: at a game's
    // start the freeing of its loader's blocks took the timeline's thread 7 to 40 ms, and vertical blanks went out up to
    // 33 ms late. Counted again only once the compile thread has done the last.
    const bool elsewhere = compile_thread && device_timeline;
    if (elsewhere && ci.collect_asked.load(std::memory_order_acquire)) return;
    if (free_dead) {
        // The device thread collects while thread 0 runs too: its blocks are checked then.
        for (u32 t = device_timeline ? 0 : 1; t < THREADS; ++t) {
            const u32 seq = free_seq[t].load(std::memory_order_acquire);
            if ((seq & 1) && seq == free_dead_seq[t]) return;
        }
        if (elsewhere) {
            ci.collect_asked.store(free_dead, std::memory_order_release);
            free_dead = 0;
            wake_compiler();
            return;
        }
        ci.collect_first(free_dead);
        free_dead = 0;
    }
    const size_t n = elsewhere ? ci.dropped_soon() : ci.dropped();
    if (!n) return;
    for (u32 t = 0; t < THREADS; ++t) free_dead_seq[t] = free_seq[t].load(std::memory_order_acquire);
    free_dead = n;
}

// A frame's `budget` of machine time, free running: thread 0's chunks on this thread, and after each
// the timeline brought to the host clock's time, event by event; with thread 0 parked, a sleep
// until its bell or the next event.
void core::run_free(u64 budget) {
    if (!free_running.load(std::memory_order_acquire)) {
        if (!ensure_workers()) {
            threads[0].stop("free running: the host could not start the CPU workers");
            return;
        }
        threaded = true;
        ci.shared = true;
        ci.free_running = true;
        iic.hold_ipis = false;
        {
            const char *poll = test_env("XBOX360_IDLE_POLL_US");
            idle_poll_ticks = poll ? std::max<u64>(1, host_clock.counter_hz * std::strtoull(poll, nullptr, 10) / 1'000'000) : 0;
            {
                const char *us = test_env("XBOX360_MICROSLEEP_US");
                microsleep_ticks = us ? host_clock.counter_hz * std::strtoull(us, nullptr, 10) / 1'000'000 : 0;
                microsleep_armed_at.fill(0);
                microsleeps.fill(0);
                spin_census = test_env("XBOX360_SPIN_CENSUS") != nullptr;
            }
            kicks_off = test_env("XBOX360_NO_KICKS") != nullptr;
            if (const char *j = test_env("XBOX360_JITTER")) {
                char *end{};
                jitter_permille = static_cast<u32>(std::strtoul(j, &end, 10));
                const u64 us = *end == ',' ? std::strtoull(end + 1, &end, 10) : 2000;
                const u64 seed = *end == ',' ? std::strtoull(end + 1, nullptr, 10) : 1;
                jitter_max_ticks = std::max<u64>(1, host_clock.counter_hz * us / 1'000'000);
                for (u32 t = 0; t < HOST_THREADS; ++t) jitter_state[t] = (seed + t) * 0x9E3779B97F4A7C15ull | 1;
                std::fprintf(stderr, "[xbox360] jitter: %u in 1000 turns paused up to %llu us (seed %llu)\n", jitter_permille,
                             static_cast<unsigned long long>(us), static_cast<unsigned long long>(seed));
            }
        }
        iic.new_round();
        for (auto &b : free_bells) b.rung.store(0, std::memory_order_relaxed);
        // The time base live: the timeline's ticks plus the host clock's time since its last step
        // (a guest's short mftb delay would otherwise wait for the timeline's next event). Native
        // code built so far reads the shared TB itself: dropped.
        PPC::jit::live_time_base = true;
        // Native mftb computes it itself where the host clock is the VM's counter (cntvct_el0), from
        // the real-time anchor (its two fields together, as its ldp reads them), the timeline and
        // the counter's rate in 32.32 fixed point, which live_time_base uses too
        // (XBOX360_JIT_MFTB_CALL=1: the call to read_tb, as before).
        if (host_clock.counter_is_cntvct && host_clock.counter_hz && &rt_anchor_machine == &rt_anchor_counter + 1 &&
            !test_env("XBOX360_JIT_MFTB_CALL"))
            PPC::jit::live_tb = {&rt_anchor_counter, &machine_cycles,
                                 static_cast<u64>((static_cast<unsigned __int128>(3'200'000'000ull) << 32) / host_clock.counter_hz)};
        ci.invalidate_all();
        if (ram_in_layer) PPC::host_mmu::invalidate_all_code();
        for (auto &c : threads) {
            c.tb_seen = 0;
            c.mem.time_base = [](void *ctx, PPC::core &c) { return static_cast<core *>(ctx)->live_time_base(c); };
        }
        // Each thread's own decrementer and timer (rule 5): at EL1, where each vCPU has its timer;
        // the default (XBOX360_LOCAL_DEC=0: the timeline's, as before). A running thread's timer is
        // armed too, its expiry taking the chain's budget (XBOX360_DEC_ARM_RUNNING=0: taken between
        // chunks). Measured level with the timeline's to the 1888 dashboard (60 and 70 s against 70
        // and 70, both at real time) once the machine lock left the threads' turns and the scan-out
        // left the machine thread; slower before that (X360_PPC_JIT_DESIGN.md, rule 5).
        {
            const char *local = test_env("XBOX360_LOCAL_DEC");
            dec_local = g_cpu_workers.start != nullptr && !(local && local[0] == '0');
            const char *running = test_env("XBOX360_DEC_ARM_RUNNING");
            arm_running = !(running && running[0] == '0');
        }
        // XBOX360_NATIVE_IRQ=0 (a test switch): external interrupts let through by native code are taken by C. So too where each
        // is to be seen (their latencies, the MMU trace), or where the machine's lock is wanted at every turn.
        if (const char *native = test_env("XBOX360_NATIVE_IRQ"); dec_local && !lock_every_turn && !irq_latency && !mmu_trace && !(native && native[0] == '0'))
            for (u32 t = 0; t < THREADS; ++t) {
                static_assert(sizeof(std::atomic<u64>) == sizeof(u64) && offsetof(IIC::thread_block, fresh) == offsetof(IIC::thread_block, pending) + 4);
                threads[t].irq_pending = reinterpret_cast<const u64 *>(&iic.blocks[t].pending);
                threads[t].irq_priority = &iic.blocks[t].task_priority;
                threads[t].irq_counts = reinterpret_cast<u64 *>(&irq_taken[t][0]);
            }
        if (dec_local) {
            dec_armed.fill(~0ull);
            for (auto &c : threads) {
                c.start_live_dec();
                if (arm_running)
                    c.mem.dec_written = [](void *ctx, PPC::core &c) { static_cast<core *>(ctx)->arm_dec(c); };
            }
            // A running thread's expiry takes its chain's budget (jit_guards::kick_budget, as a
            // kick's): no page table edited (a sleeping one's wait ends by itself).
            g_jit_guards.timer_events = arm_running;
        }
        // XBOX360_HW_WATCH: the hit handler set here, inside the VM, the host's watchpoints known; the
        // watch itself armed at its start frame (free_turn).
        if (hw_watch.bytes && !hw_watch.active.load(std::memory_order_acquire) && !hw_watch.off) {
            if (!g_host_debug.set_watchpoint || !g_host_debug.watchpoints || !g_host_debug.watchpoints()) {
                std::fprintf(stderr, "[xbox360] XBOX360_HW_WATCH: this host gives no hardware watchpoints (EL1 under HVF only): nothing watched\n");
                hw_watch.bytes = 0;
            } else {
                std::fprintf(stderr, "[xbox360] XBOX360_HW_WATCH: %#x bytes at physical %08x, %s%s, %llu hits; %u watchpoints\n", hw_watch.bytes,
                             hw_watch.physical, hw_watch.read ? "reads" : "", hw_watch.write ? (hw_watch.read ? " and writes" : "writes") : "",
                             static_cast<unsigned long long>(hw_watch.budget), g_host_debug.watchpoints());
                g_host_debug.set_watch_handler(&core::hw_watch_hit, this);
                // Only vCPUs a guest thread runs on arm them (free_turn adds each): the device
                // thread's own reads of the same RAM are not the guest's.
                if (g_host_debug.set_watch_vcpus) g_host_debug.set_watch_vcpus(0);
            }
        }
        const char *cores_from = "by XBOX360_HOST_CORES"; // (for the log: who chose)
        {
            // A Xenon core's two threads on one host thread (core_loop): three host cores, the default (the owner,
            // 2026-12-16: "we should default to 3. We're on a power budget"). XBOX360_HOST_CORES=6: a host thread each, the
            // default where the host says so (cpu_workers::thread_each: a Steam Deck. Far Cry 3 there 28-30 pictures a second
            // with six and 23-28 with three, at the same 15 W; Dragon's Dogma 30 with both, at 0 to 0.8 W more with six).
            const char *cores = test_env("XBOX360_HOST_CORES");
            const unsigned long asked = cores ? std::strtoul(cores, nullptr, 10) : g_cpu_workers.thread_each ? 6 : 0;
            if (!cores) cores_from = g_cpu_workers.thread_each ? "the default on a Steam Deck" : "the default";
            core_mode = false;
            if (asked != 6) {
                if (dec_local && arm_running && device_timeline && g_cpu_workers.start) core_mode = true;
                else if (asked == 3)
                    std::fprintf(stderr, "[xbox360] XBOX360_HOST_CORES=3 needs each vCPU's own timer (EL1, XBOX360_LOCAL_DEC and "
                                         "XBOX360_DEC_ARM_RUNNING on) and the device thread's timeline: six host threads as before\n");
            }
            if (!core_mode && asked != 6) cores_from = "no timer of its own for each vCPU, or no device thread, for three";
            core_split = core_mode && asked == 4 ? 1 : 0;
            // The slice: 25 us on macOS (100 until 2026-12-25), 100 elsewhere. At 100, Skyrim's rendezvous of its threads at
            // its first load was missed now and then and the game stood still (2 of 25 runs at 100, none of 18 and of three
            // 29-disc sweeps at 25); the shorter turns cost 0.2-0.8% of one host core more there (X360_SWEEP.md, 2026-12-24
            // night). Every number is the Mac's (HVF): a turn's end costs more under WHP and KVM, so the other hosts keep
            // 100 until 25 has been measured on them.
#if defined(__APPLE__)
            constexpr u64 slice_us = 25;
#else
            constexpr u64 slice_us = 100;
#endif
            const char *slice = test_env("XBOX360_CORE_SLICE_US");
            core_slice_ticks = host_clock.counter_hz * (slice ? std::strtoull(slice, nullptr, 10) : slice_us) / 1'000'000;
            core_timer_at = core_slice_end = {};
            // Every thread taken as runnable until its first turn: a core's first turn ended only at its slice. Taken
            // as idle, that turn had no end but a kick or its timer, and where free running began inside a rendezvous
            // (the kernel's time-base barrier between POST 66 and 69, each thread spinning on its byte of a word the
            // others set theirs in), a core's first thread spun for its partner, which could not run, until its
            // decrementer, up to 43 s: no picture by 15 s (a build whose timing had moved hung 1 boot in 3 so).
            core_runnable.fill(true);
            core_spun = {};
            park_until = park_began = take_wait = {};
            wait_look_at = {};
            for (auto &ask : wait_ask) ask.store(0, std::memory_order_relaxed);
            if (const u32 were = wait_parked.exchange(0, std::memory_order_seq_cst)) poll_parked.fetch_and(~were, std::memory_order_seq_cst);
        }
        for (u32 t = 0; t < THREADS; ++t) free_cycles_from[t] = threads[t].cycles;
        free_counter_from = host_clock.counter();
        free_running.store(true, std::memory_order_release);
        pool.generation.fetch_add(1, std::memory_order_release);
        pool.kick.fetch_add(1, std::memory_order_release);
        if (g_cpu_workers.start)
            for (unsigned k = 1; k < (device_thread ? HOST_THREADS : THREADS); ++k) g_cpu_workers.wake(g_cpu_workers.host, k);
        else pool.kick.notify_all();
        std::fprintf(stderr, "[xbox360] free running from %llu machine cycles: six threads on %s (%s)%s\n",
                     static_cast<unsigned long long>(machine_cycles),
                     core_split ? "four host threads, core 0's two each on one of its own" : core_mode ? "three host threads, a core's two on each" : "host threads of their own",
                     cores_from,
                     device_timeline ? ", the timeline and the GPU on a device thread" : device_thread ? ", the GPU on a device thread" : "");
    }
    PPC::core &c0 = threads[0];
    tls_cpu = &c0;
    frame_running.store(true, std::memory_order_release); // (the clock's limit past a frame's end is off: CLOCK_PAST)
    const u64 end = run_to ? run_to : machine_cycles + budget;
    static const bool debug = test_env("XBOX360_FREE_DEBUG") != nullptr;
    bool ok = true;
    if (device_timeline) {
        // The device thread advances the machine to the frame's end, and rings thread 0 there:
        // until then this host thread runs thread 0, asleep while it has nothing to run.
        // XBOX360_TEST_LATE_FRAMES=from,to,ms (a test switch): each frame from `from` to `to` begins that late, its thread held
        // here first (as a cold shader compile or a picture written can hold it), so the timeline is at the frame's end before
        // the frame's first turn.
        if (static const char *late = test_env("XBOX360_TEST_LATE_FRAMES"); late) {
            static const u64 from = std::strtoull(late, nullptr, 0), to = std::strchr(late, ',') ? std::strtoull(std::strchr(late, ',') + 1, nullptr, 0) : from,
                             ms = std::strrchr(late, ',') ? std::strtoull(std::strrchr(late, ',') + 1, nullptr, 0) : 0;
            if (frames >= from && frames <= to)
                for (const u64 until = host_clock.counter() + host_clock.counter_hz * ms / 1000; host_clock.counter() < until;) emu_cpu_relax();
        }
        free_end.store(end, std::memory_order_release);
        free_wake(DEVICE);
        if (core_mode) {
            core_loop(0, end);
            tls_cpu = &c0;
        }
        while (!core_mode && std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire) < end && !stopped_thread()) {
            free_steps.fetch_add(1, std::memory_order_relaxed);
            microsleep_arm(0);
            if (free_turn(c0)) {
                microsleep_after(0);
                continue;
            }
            const u64 now = host_clock.counter();
            free_wait(0, look_again_at(0));
            ++rt_waits;
            rt_wait_ticks += host_clock.counter() - now;
        }
        ok = false;
    }
    while (ok && machine_cycles < end && !stopped_thread()) {
        free_steps.fetch_add(1, std::memory_order_relaxed);
        if (!free_turn(c0)) {
            u64 event;
            {
                const machine_guard guard(*this);
                event = std::min(next_event(), end);
            }
            const u64 now = host_clock.counter();
            u64 until = rt_counter_at(event);
            if (const u64 look = look_again_at(0)) until = std::min(until, look);
            if (until > now) {
                free_wait(0, until);
                ++rt_waits;
                rt_wait_ticks += host_clock.counter() - now;
            }
        }
        const u64 target = std::min(std::max(machine_cycles, rt_machine_at(host_clock.counter())), end);
        free_where[0].store(4, std::memory_order_relaxed);
        {
            const machine_guard guard(*this);
            while (ok && machine_cycles < target) {
                const u64 step = std::min(target - machine_cycles, std::max<u64>(next_event() - machine_cycles, 1));
                ok = advance_machine(step);
            }
            if (dec_local && arm_running) timeline_due = rt_counter_at(std::min(next_event(), end));
        }
        // The GPU's steps the timeline owes, the machine's lock let go; the audio's millisecond
        // where no idle thread took it within 2 ms.
        free_where[0].store(10, std::memory_order_relaxed);
        if (device_thread) {
            // The device thread's: woken where the timeline owes the GPU a step.
            if (gpu_tick_owed.load(std::memory_order_acquire) ||
                std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire) >= xenos_gpu.display_due)
                free_wake(DEVICE);
        } else if (ok) ok = gpu_steps();
        free_where[0].store(11, std::memory_order_relaxed);
        if (audio_queued.load(std::memory_order_acquire) && host_clock.counter() - audio_queued_at > host_clock.counter_hz / 500) audio_work(true);
        free_where[0].store(5, std::memory_order_relaxed);
        free_collect();
        if (debug) free_debug(end);
    }
    tls_cpu = nullptr;
    if (real_time) frame_left.store(std::max(std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire), rt_machine_at(host_clock.counter())), std::memory_order_release);
    frame_running.store(false, std::memory_order_release);
    if (const u64 clock = rt_machine_at(host_clock.counter()); clock > machine_cycles)
        perf_late_cycles.store(clock - machine_cycles, std::memory_order_relaxed);
    else perf_late_cycles.store(0, std::memory_order_relaxed);
    if (stopped_thread()) free_stop();
    else if (pause_asked.load(std::memory_order_acquire)) begin_hold();
}
