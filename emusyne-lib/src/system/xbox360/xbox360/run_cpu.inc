void core::run_cpu(u64 budget) {
    if (smc.reboot_asked.load(std::memory_order_acquire)) reboot();
    if (real_time && rt_unanchored) {
        rt_anchor_counter = host_clock.counter();
        rt_anchor_machine = machine_cycles;
        rt_unanchored = rt_suspended = false;
        rt_resumed.store(false, std::memory_order_relaxed);
    }
    if (real_time && rt_suspended) {
        // Back from the frontend's pause (it called play): the clock starts again from where the
        // machine stood when it stopped, as the Xbox's resume does. Any other gap between frames (a
        // slow frame, a host hitch) is time the machine catches up.
        if (rt_resumed.exchange(false, std::memory_order_acq_rel)) {
            rt_anchor_machine = std::max(machine_cycles, rt_machine_at(rt_suspend_counter));
            rt_anchor_counter = host_clock.counter();
            std::fprintf(stderr, "[xbox360] play: the clock started again at %llu machine cycles (the machine at %llu: %.2f ms ahead)\n",
                         static_cast<unsigned long long>(rt_anchor_machine), static_cast<unsigned long long>(machine_cycles),
                         static_cast<double>(rt_anchor_machine - machine_cycles) / 3.2e6);
        }
        rt_suspended = false;
    }
    // Held for the frontend's pause: ended by the first frame after its play (one before it runs held), the clock started
    // again first. A thread woken before that read the time base on the old anchor, the pause's length ahead, and each
    // thread's is never let go back (tb_seen): its time stood still for as long as the pause had been (a boot animation
    // paused 16 s then took the GPU for hung, its time not moving).
    if (free_hold.load(std::memory_order_acquire) && !pause_asked.load(std::memory_order_acquire)) end_hold();
    if (real_time && !stopped_thread() && (free_running.load(std::memory_order_acquire) || free_ready())) {
        run_free(budget);
        rt_suspend_counter = host_clock.counter();
        rt_suspended = true;
        // XBOX360_TEST_PAUSE=frame,ms,lock ms (a test switch): after that frame a pause as a frontend makes one (pause(), its
        // thread away for `ms`, play()), with the machine's lock held from its start for `lock ms` and the timeline's thread
        // rung into it, as when an inspector reads memory while the machine is paused: no display event may go out in it, and
        // the vertical blanks must come again at once after it.
        if (static const char *test = test_env("XBOX360_TEST_PAUSE"); test) {
            static const u64 at = std::strtoull(test, nullptr, 0), ms = std::strchr(test, ',') ? std::strtoull(std::strchr(test, ',') + 1, nullptr, 0) : 0,
                             lock_ms = std::strrchr(test, ',') != std::strchr(test, ',') ? std::strtoull(std::strrchr(test, ',') + 1, nullptr, 0) : 0;
            static bool done = false;
            if (!done && frames >= at && !stopped_thread()) {
                done = true;
                pause();
                const u64 from = host_clock.counter(), hz = host_clock.counter_hz;
                {
                    const machine_guard held(*this);
                    free_wake(DEVICE);
                    while (host_clock.counter() - from < hz * lock_ms / 1000) emu_cpu_relax();
                }
                while (host_clock.counter() - from < hz * ms / 1000) emu_cpu_relax();
                play();
            }
        }
        if (PPC::core *c = stopped_thread(); c && !stop_reported) {
            running = c;
            report_stop();
        }
        return;
    }
    if (free_code_left) {
        free_code_left = false;
        ci.invalidate_all();
        if (ram_in_layer) PPC::host_mmu::invalidate_all_code();
    }
    while (budget && !stopped_thread()) {
        // A round of turns: IPIs sent in the last become deliverable (IIC::thread_block::fresh).
        iic.new_round();
        if (hits_from && machine_cycles >= hits_from) {
            ci_enabled = false;
            for (auto &c : threads) c.hits_left = 10000;
            hits_from = 0;
            std::fprintf(stderr, "[xbox360] PC hits armed at %llu cycles; the plain interpreter from here\n",
                         static_cast<unsigned long long>(machine_cycles));
        }
        // The JIT's async compiles need the workers in either mode (in the reference mode they do
        // nothing else): started at the first slice.
        if (ci_enabled && ci.jit && !ci.jit_sync && !pool.started && !ensure_workers()) ci.jit_sync = true;
        const bool parallel = parallel_ready();
        u64 slice = std::min(budget, parallel ? quantum : SLICE);
        // Every thread parked in the idle loop: on to the next event at once, no thread running.
        bool all_parked = idle_parking;
        for (auto &c : threads)
            if (all_parked && !c.suspended) all_parked = idle_parked(c);
        if (all_parked) {
            slice = std::min(budget, std::max<u64>(next_event() - machine_cycles, 1));
            park_skipped += slice;
        }
        // XBOX360_STATE_PCS=from,to (cycles; a debugging aid): each slice between them, where each thread is and what it has taken.
        static const std::pair<u64, u64> told = [] {
            const char *v = test_env("XBOX360_STATE_PCS");
            char *end = nullptr;
            const u64 from = v ? std::strtoull(v, &end, 0) : ~0ull;
            return std::pair<u64, u64>{from, end && *end == ',' ? std::strtoull(end + 1, nullptr, 0) : ~0ull};
        }();
        PPC::tell_interrupts = PPC::ci::tell_chains = machine_cycles >= told.first && machine_cycles < told.second && test_env("XBOX360_STATE_CHAINS");
        if (machine_cycles >= told.first && machine_cycles < told.second) {
            std::fprintf(stderr, "[xbox360 pcs] %llu%s", static_cast<unsigned long long>(machine_cycles), all_parked ? " parked" : "");
            for (const auto &c : threads)
                std::fprintf(stderr, " %llx:%llx:%llx:%llx", static_cast<unsigned long long>(c.regs.pc), static_cast<unsigned long long>(c.regs.lr), static_cast<unsigned long long>(c.interrupts_taken),
                             static_cast<unsigned long long>(state_hash(c) & 0xffff));
            std::fprintf(stderr, "\n");
        }
        if (state_period && machine_cycles >= state_next) {
            u64 h = 0;
            for (const auto &c : threads) h = h * 31 + state_hash(c);
            std::fprintf(stderr, "[xbox360 state] hash %llu %016llx\n", static_cast<unsigned long long>(machine_cycles),
                         static_cast<unsigned long long>(h));
            // XBOX360_STATE_HASH_RAM=1: each thread's registers and vectors, and each megabyte of memory, by itself: what two
            // runs (two tiers) first differ in.
            static const bool with_memory = test_env("XBOX360_STATE_HASH_RAM") != nullptr;
            if (with_memory) {
                std::string line;
                char text[40];
                for (const auto &c : threads)
                    std::snprintf(text, sizeof text, " %016llx/%016llx", static_cast<unsigned long long>(state_hash(c)),
                                  static_cast<unsigned long long>(vector_hash(c))),
                        line += text;
                line += " ram";
                for (size_t at = 0; at < RAM_SIZE; at += 1u << 20) std::snprintf(text, sizeof text, " %08x", memory_hash(ram + at, 1u << 20)), line += text;
                std::fprintf(stderr, "[xbox360 state] parts %llu%s\n", static_cast<unsigned long long>(machine_cycles), line.c_str());
            }
            // XBOX360_STATE_HASH_DUMP=n,path: RAM as it stands at the nth hash (XBOX360_RAM_DUMP_BYTES: its first bytes only).
            if (static const char *dump = test_env("XBOX360_STATE_HASH_DUMP"); dump && ram) {
                static u64 point = 0;
                char *path = nullptr;
                const u64 wanted = std::strtoull(dump, &path, 0);
                if (++point == wanted && *path == ',') {
                    u64 bytes = RAM_SIZE;
                    if (const char *limit = test_env("XBOX360_RAM_DUMP_BYTES")) bytes = std::min<u64>(RAM_SIZE, std::strtoull(limit, nullptr, 0));
                    if (FILE *f = std::fopen(path + 1, "wb")) {
                        const size_t written = std::fwrite(ram, 1, bytes, f);
                        std::fclose(f);
                        std::fprintf(stderr, "[xbox360 state] RAM at hash %llu written to %s (%zu bytes)\n",
                                     static_cast<unsigned long long>(point), path + 1, written);
                    }
                }
            }
            // The bench line: host time since the first hash, and the time spent compiling. A span's
            // speed is its time less its compiles, exact with compiles synchronous (XBOX360_JIT_SYNC=1):
            // compile_ms sums every thread's, so with async compiles it overlaps the run.
            static const auto first = std::chrono::steady_clock::now();
            std::fprintf(stderr, "[xbox360 bench] %llu wall_ms %.1f compile_ms %.1f\n",
                         static_cast<unsigned long long>(machine_cycles),
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - first).count(),
                         static_cast<double>(ci.compile_ns.load(std::memory_order_relaxed)) / 1e6);
            while (state_next <= machine_cycles) state_next += state_period;
        }
        bool any = all_parked;
        if (parallel && !all_parked) {
            // At the barrier, in thread order: interrupts taken, parked threads left out; then the
            // quantum on every other thread at once.
            std::array<bool, 6> runs{};
            for (u32 t = 0; t < THREADS; ++t) {
                PPC::core &c = threads[t];
                running = &c;
                take_external(c, true);
                runs[t] = !idle_parked(c);
                if (runs[t]) ++park_stats[t].ran;
                else ++park_stats[t].parked;
            }
            run_parallel(slice, runs);
            running = &threads[0];
            any = true;
        }
        for (auto &c : threads) {
            if (c.suspended || all_parked || parallel) continue;
            any = true;
            running = &c;
            if (machine_cycles >= slice_log_from && machine_cycles < slice_log_to) log_state(c, "slice");
            if (trace_at && machine_cycles >= trace_at && c.trace && c.trace_from == ~0ull) c.trace_from = c.cycles;
            // An interrupt pending at the thread when its slice starts is taken first.
            take_external(c, true);
            if (idle_parked(c)) {
                ++park_stats[c.regs.pir].parked;
                continue;
            }
            ++park_stats[c.regs.pir].ran;
            if (ci_enabled) ci.run(c, slice);
            else c.run(slice);
            if (c.stopped) break;
            if (c.stopped) break;
        }
        if (stopped_thread()) break;
        if (!any) {
            threads[0].stop("every thread is suspended, and nothing modelled can wake one");
            break;
        }
        if (!real_time) {
            if (!advance_machine(slice)) break;
            budget -= slice;
            continue;
        }
        // Real time: with every thread idle, the machine waits in real time for its next event
        // (the Xbox's park: a spin when it is near, the host's wait otherwise); then it is advanced
        // to the clock's time, event by event, within the frame's budget.
        u64 event = 0;
        if (all_parked) {
            event = next_event();
            const u64 until = rt_counter_at(event), now = host_clock.counter();
            if (until > now) {
                if (until - now < host_clock.spin_limit()) host_clock.spin_until(until);
                else host_clock.wait_until(until);
                ++rt_waits;
                rt_wait_ticks += host_clock.counter() - now;
            }
        }
        u64 target = std::max(machine_cycles, rt_machine_at(host_clock.counter()));
        if (all_parked) target = std::max(target, event);
        target = std::min(target, machine_cycles + budget);
        bool advanced = true;
        while (advanced && machine_cycles < target) {
            const u64 step = std::min(target - machine_cycles, std::max<u64>(next_event() - machine_cycles, 1));
            advanced = advance_machine(step);
            if (advanced) budget -= step;
        }
        if (!advanced) break;
    }
    if (real_time) {
        rt_suspend_counter = host_clock.counter();
        rt_suspended = true;
        const u64 clock = rt_machine_at(rt_suspend_counter);
        perf_late_cycles.store(clock > machine_cycles ? clock - machine_cycles : 0, std::memory_order_relaxed);
    }
    if (PPC::core *c = stopped_thread(); c && !stop_reported) {
        running = c;
        report_stop();
    }
}
