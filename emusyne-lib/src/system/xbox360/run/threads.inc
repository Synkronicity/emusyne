void core::smt_mark(u32 t, bool running, u64 now) {
    smt_running[t] = running;
    smt_core &k = smt[t / 2];
    const std::lock_guard held(k.lock);
    if (k.both_since && now > k.both_since) k.both_ticks += now - k.both_since;
    k.running[t & 1] = running;
    k.both_since = k.running[0] && k.running[1] ? now : 0;
}

void core::microsleep_arm(u32 t) {
    if (spin_census && !core_mode) {
        std::atomic_ref<u8>(threads[t].spin_yield).store(1, std::memory_order_relaxed);
        return;
    }
    if (!microsleep_ticks || core_mode) return;
    if (const u64 now = host_clock.counter(); now - microsleep_armed_at[t] >= host_clock.counter_hz / 1000) {
        microsleep_armed_at[t] = now;
        std::atomic_ref<u8>(threads[t].spin_yield).store(1, std::memory_order_relaxed);
    }
}

void core::microsleep_after(u32 t) {
    if (spin_census && !core_mode) {
        if (std::atomic_ref<u8>(threads[t].spin_yield).load(std::memory_order_relaxed) != 2) return;
        std::atomic_ref<u8>(threads[t].spin_yield).store(0, std::memory_order_relaxed);
        if (frames >= profile_from && frames < profile_to) ++spin_hits[t][threads[t].regs.pc];
        return;
    }
    if (!microsleep_ticks || core_mode || std::atomic_ref<u8>(threads[t].spin_yield).load(std::memory_order_relaxed) != 2) return;
    std::atomic_ref<u8>(threads[t].spin_yield).store(0, std::memory_order_relaxed);
    ++microsleeps[t];
    free_where[t].store(3, std::memory_order_relaxed);
    free_wait(t, host_clock.counter() + microsleep_ticks);
}

void core::free_wake(u32 t) {
    free_bell &b = free_bells[t];
    b.rung.store(1, std::memory_order_seq_cst);
    // The command processor's thread on the host (gpu_on_host): its condition variable.
    if (t == GPUT && gpu_on_host.load(std::memory_order_acquire)) {
        { const std::lock_guard held(b.lock); }
        b.cv.notify_one();
        return;
    }
    const bool asleep = b.sleeping.load(std::memory_order_seq_cst);
    if (t < THREADS) late_wake[t].store(host_clock.counter() << 1 | (asleep ? 1 : 0), std::memory_order_relaxed);
    if (core_mode && t < THREADS) {
        const u32 w = worker_of(t);
        if (asleep) {
            g_cpu_workers.wake(g_cpu_workers.host, w);
            return;
        }
        // Its core's host thread is the caller's: the other thread's chain (if it is in one) leaves
        // soon, for this one's turn. Another host thread's: kicked, whichever of the two it runs.
        if (tls_core == static_cast<int>(w)) {
            if (tls_cpu && tls_cpu != &threads[t]) ci.leave_soon();
        } else if (g_cpu_workers.kick && !kicks_off) {
            ++free_kicks;
            // Whichever of the two runs leaves at its next guard store by its word, with no interrupt sent; a chain of the
            // CI's at its chunk's end.
            if (ci.asks_by_word()) {
                PPC::jit::ask_leave(threads[t]);
                if (shares_core(t)) PPC::jit::ask_leave(threads[t ^ 1]);
            } else g_cpu_workers.kick(g_cpu_workers.host, w);
        }
        return;
    }
    if (!asleep) {
        // Running: stopped at its next native block entry (its kick handler arms its event pages),
        // unless the caller is that thread (it looks between its chunks). Without kicks it takes
        // the interrupt at its chunk's end.
        if (t < THREADS && g_cpu_workers.kick && !kicks_off && tls_cpu != &threads[t]) {
            ++free_kicks;
            if (ci.asks_by_word()) PPC::jit::ask_leave(threads[t]);
            else g_cpu_workers.kick(g_cpu_workers.host, t);
        }
        return;
    }
    if (g_cpu_workers.start) g_cpu_workers.wake(g_cpu_workers.host, t);
    else {
        { const std::lock_guard held(b.lock); }
        b.cv.notify_one();
    }
}

bool core::free_turn(PPC::core &c) {
    if (g_jit_guards.count_turns) __atomic_add_fetch(&g_jit_guards.turns[c.regs.pir], 1, __ATOMIC_RELAXED);
    free_parked[c.regs.pir] = false;
    if (c.stopped || std::atomic_ref<bool>(c.suspended).load(std::memory_order_acquire)) {
        if (park_until[c.regs.pir]) park_drop(c.regs.pir);
        if (PPC::jit::cycle_tally && !tally_idle_since[c.regs.pir]) {
            const u64 now = host_clock.counter();
            std::atomic_ref<u64>(tally_idle_since[c.regs.pir]).store(now, std::memory_order_release);
            if (smt_running[c.regs.pir]) smt_mark(c.regs.pir, false, now);
        }
        return false;
    }
    bool parked;
    free_where[c.regs.pir].store(1, std::memory_order_relaxed);
    if (dec_local) c.check_live_dec();
    const u32 t = c.regs.pir;
    // Three cores: a thread parked (park) is passed by until an event or its limit, unless its
    // decrementer or an interrupt is pending for it.
    if (park_until[t]) {
        u64 now = host_clock.counter();
        // A waiting loop's park (wait_begin): its own bytes say whether the loop goes on, not the machine's events.
        const bool waiting = (wait_parked.load(std::memory_order_seq_cst) >> t) & 1;
        // A yield's park (native_call::yield_now with three host threads): its limit, the decrementer or an interrupt end
        // it, not the machine's events.
        const bool timed = (yield_parked.load(std::memory_order_seq_cst) >> t) & 1;
        const bool event = !waiting && !timed && park_events.load(std::memory_order_seq_cst) != park_seen[t];
        const bool pending = std::atomic_ref<bool>(c.dec_pending).load(std::memory_order_acquire) ||
                             ((c.regs.msr & PPC::MSR_EE) && iic.version[t].load(std::memory_order_acquire) != iic_seen[t]);
        // A poll park (poll_call): its word changed, or its next look is due before its limit (then it waits again, and the core's
        // timer is set for that look).
        const bool polling = !waiting && ((poll_parked.load(std::memory_order_seq_cst) >> t) & 1);
        const bool touched = waiting && ((wait_touched.load(std::memory_order_seq_cst) >> t) & 1);
        const bool changed = waiting ? touched || !wait_holds(t) : polling && poll_word(t) != poll_initial[t];
        const bool moved = waiting && c.regs.pc != wait_pc[t]; // (the thread started again elsewhere while it slept)
        if ((polling || waiting) && !event && !pending && !changed && !moved && now >= park_until[t] && now < poll_limit[t]) {
            park_until[t] = std::min(poll_limit[t], now + poll_check);
            if (core_mode) core_arm(worker_of(t), false);
        }
        // A read that waits for the GPU (pass_turn): on when its batch is done, or after 50 ms by the read itself.
        if (take_wait[t] && !pending && now >= park_until[t]) {
            const auto &r = xenos_gpu.cp.renderer;
            if (r.wait_finished && !r.wait_finished(r.context, take_wait[t], 0) && now - take_since[t] < host_clock.counter_hz / 20) {
                park_until[t] = now + take_look.load(std::memory_order_relaxed);
                core_arm(worker_of(t), false);
            }
        }
        if (!event && !pending && !changed && !moved && now < park_until[t]) {
            if (PPC::jit::cycle_tally && !tally_idle_since[t]) {
                std::atomic_ref<u64>(tally_idle_since[t]).store(now, std::memory_order_release);
                if (smt_running[t]) smt_mark(t, false, now);
            }
            return false;
        }
        this->parked.fetch_and(~(1u << t), std::memory_order_seq_cst);
        if (waiting) {
            wait_parked.fetch_and(~(1u << t), std::memory_order_seq_cst);
            poll_parked.fetch_and(~(1u << t), std::memory_order_seq_cst);
            const u64 ticks = now - park_began[t];
            ++wait_parks[t];
            wait_ticks[t] += ticks;
            if (wait_at_site[t]) wait_sites[wait_at_site[t] - 1].ticks.fetch_add(ticks, std::memory_order_relaxed);
            // Looked at again soon. After an interrupt the same loop most likely goes on, once its handler is through (looks at
            // 30, 90, 210, 450 and 930 us). After a change the thread has work, or spins for a lock it may now get: longer.
            wait_from_ask[t] = false;
            // A store-conditional to one of its words that left the bytes as they were (a lock taken again): the thread spins
            // for real a while, as the console's would, before its loop's call parks it again.
            if (touched) wait_quiet_until[t] = now + host_clock.counter_hz / 10'000;
            if (wait_at_site[t]) wait_tries[t] = 0, wait_look_at[t] = 0; // (its loop's own call asks at its next round)
            else if (changed) wait_look_soon(t, now, 4, 100);
            else wait_look_soon(t, now, 5, pending ? 30 : 20);
            const std::lock_guard held(wait_lock);
            wait_count &n = wait_counts[wait_loops[t].at];
            ++n.parks;
            n.ticks += ticks;
            n.longest = std::max(n.longest, ticks);
            ++(changed ? n.changed : pending ? n.interrupted : moved ? n.other : n.limit);
        } else if (polling) {
            poll_parked.fetch_and(~(1u << t), std::memory_order_seq_cst);
            poll_watch[t].store(~0ull, std::memory_order_relaxed);
            ++poll_parks[t];
            poll_park_ticks[t] += now - park_began[t];
            poll_site &site = poll_sites[poll_site_of[t]];
            site.parks.fetch_add(1, std::memory_order_relaxed);
            site.ticks.fetch_add(now - park_began[t], std::memory_order_relaxed);
            if (changed) {
                ++poll_changed[t];
                site.by_change.fetch_add(1, std::memory_order_relaxed);
            } else if (event || pending) site.by_event.fetch_add(1, std::memory_order_relaxed);
            else {
                ++poll_timeouts[t];
                site.by_limit.fetch_add(1, std::memory_order_relaxed);
            }
            if (now - park_began[t] > site.longest.load(std::memory_order_relaxed)) site.longest.store(now - park_began[t], std::memory_order_relaxed);
        } else if (timed) {
            yield_parked.fetch_and(~(1u << t), std::memory_order_seq_cst);
            (take_wait[t] ? take_park_ticks : yield_sleep_ticks)[t] += now - park_began[t];
            take_wait[t] = 0;
        } else {
            ++park_sleeps[t];
            park_ticks[t] += now - park_began[t];
            if (!event && !pending) ++park_timeouts[t];
        }
        park_until[t] = 0;
        park_seen[t] = park_events.load(std::memory_order_seq_cst);
    }
    // Rule 5, a thread's own interrupts its own: nothing new at the controller for it since it
    // found nothing deliverable there (or EE clear), no decrementer pending, and away from the idle
    // loop: the turn needs no machine lock. A change it misses here rings its bell and comes at the
    // next turn, as before.
    const bool idle_pc = idle_parking && idle_top_of(c.regs.pc);
    const bool quiet = !std::atomic_ref<bool>(c.dec_pending).load(std::memory_order_acquire) && !idle_pc &&
                       (!(c.regs.msr & PPC::MSR_EE) || (iic_none[t] && iic.version[t].load(std::memory_order_acquire) == iic_seen[t]));
    if (quiet && !lock_every_turn) parked = false;
    else {
        // The controller's state is behind its own lock, the decrementer's flag is atomic, the
        // translation for the idle loop's byte takes the TLB's sequence lock as any load's does, and
        // the rest is the thread's own registers: no machine lock (XBOX360_LOCK_EVERY_TURN=1: taken).
        std::optional<machine_guard> guard;
        if (lock_every_turn) guard.emplace(*this);
        free_where[t].store(7, std::memory_order_relaxed);
        const u32 version = iic.version[t].load(std::memory_order_acquire);
        take_external(c, true);
        free_where[t].store(8, std::memory_order_relaxed);
        parked = idle_parked(c);
        iic_seen[t] = version;
        iic_none[t] = iic.deliverable(t) == IIC::VECTOR_NONE;
    }
    if (parked) {
        ++park_stats[t].parked;
        free_parked[t] = true;
        if (PPC::jit::cycle_tally && !tally_idle_since[t]) {
            const u64 now = host_clock.counter();
            std::atomic_ref<u64>(tally_idle_since[t]).store(now, std::memory_order_release);
            if (smt_running[t]) smt_mark(t, false, now);
        }
        return false;
    }
    // Asked for (wait_round), or its time come: whether the loop it stands in is one it can only wait in.
    if (wait_loops_on && (wait_ask[t].load(std::memory_order_relaxed) || (wait_look_at[t] && host_clock.counter() >= wait_look_at[t])) && wait_begin(c)) {
        ++park_stats[t].parked;
        return false;
    }
    ++park_stats[t].ran;
    free_seq[t].fetch_add(1, std::memory_order_acq_rel);
    free_where[t].store(2, std::memory_order_relaxed);
    // XBOX360_DEC_ARM_RUNNING=1: the timer armed for a running thread too, its expiry ending the
    // chunk (a kick: the chain's budget, or free running's guard pages); thread 0's for whichever
    // comes first, its decrementer or the timeline's next event (nothing else would end its chunk
    // for the timeline).
    if (dec_local && arm_running) {
        // A timer that has fired is armed again where its deadline still stands (it came a little
        // before the decrementer or the timeline counted it): chunks end only at timers and kicks.
        const u64 armed_at = core_mode ? core_timer_at[worker_of(t)] : timer_at[t];
        arm_dec(c, armed_at && host_clock.counter() >= armed_at);
        // Its next look at whether it only waits, where that comes first (core_arm counts it in).
        if (const u64 look = wait_look_at[t]; look && !core_mode && look != timer_at[t] && (!timer_at[t] || look < timer_at[t])) {
            host_clock.arm(look);
            timer_at[t] = look;
            dec_armed[t] = ~0ull;
        }
    }
    if (jitter_permille) jitter(t);
    const u64 run_from = host_clock.counter();
    // The time it had nothing to run, at the wall clock's rate (the cycle tally).
    // The real-time stats read the time since it went idle as asleep too (rt_tally): cleared before
    // the credit is published, so they can miss it for an instant but never count it twice.
    if (PPC::jit::cycle_tally && tally_idle_since[t]) {
        c.cycles += mc_per_tick.floor(run_from - tally_idle_since[t]);
        std::atomic_ref<u64>(tally_idle_since[t]).store(0, std::memory_order_release);
        perf_cycles[t].store(c.cycles, std::memory_order_release);
    }
    if (PPC::jit::cycle_tally && !smt_running[t]) smt_mark(t, true, run_from);
    if (hw_watch.bytes && g_host_debug.current_vcpu && g_host_debug.set_watch_vcpus && frames >= hw_watch.from_frame) [[unlikely]] {
        if (!hw_watch.active.load(std::memory_order_acquire)) {
            const std::lock_guard held(hw_watch.lock);
            if (!hw_watch.active.load(std::memory_order_relaxed)) {
                // The host memory layer arms each view of the bytes as it maps it (watch.inc).
                const bool armed = PPC::host_mmu::watch(hw_watch.physical, hw_watch.bytes, hw_watch.read, hw_watch.write);
                std::fprintf(stderr, "[xbox360] XBOX360_HW_WATCH: %s at frame %llu\n", armed ? "armed" : "the host memory layer refused it",
                             static_cast<unsigned long long>(frames));
                if (!armed) hw_watch.off = true;
                hw_watch.active.store(true, std::memory_order_release);
            }
        }
        const unsigned v = g_host_debug.current_vcpu();
        const u64 bit = v < 64 ? u64{1} << v : 0;
        if (bit && !(hw_watch.vcpus.load(std::memory_order_relaxed) & bit))
            g_host_debug.set_watch_vcpus(hw_watch.vcpus.fetch_or(bit, std::memory_order_acq_rel) | bit);
    }
    if (ci_enabled) ci.run(c, FREE_CHUNK);
    else c.run(FREE_CHUNK);
    {
        // Its sleeps inside the run (parks) are not running time: credited as cycles instead.
        const u64 ran = host_clock.counter() - run_from, asleep = std::min(std::exchange(slept_in_run[t], 0), ran);
        perf_run_ticks[t].fetch_add(ran - asleep, std::memory_order_relaxed);
    }
    perf_cycles[t].store(c.cycles, std::memory_order_relaxed);
    free_seq[t].fetch_add(1, std::memory_order_release);
    // A stop is the machine thread's to report: at once, not at its next event.
    if (c.stopped && t) free_wake(0);
    return true;
}

void core::core_loop(u32 w, u64 end) {
    const auto [a, b] = turns_of(w);
    tls_core = static_cast<int>(w);
    name_host_thread(a != b ? CORE_NAMES[w] : HW_THREAD_NAMES[a]);
    place_host_thread(static_cast<int>(w), CORES + static_cast<u32>(std::popcount(core_split)));
    // The frame's host thread runs the first core. A frame whose end the clock is past as it begins (this thread was elsewhere:
    // a file written, a window dragged) still gives the core this long: with none, and every next frame late too, its two
    // threads never ran again and the game stood still for good.
    const u64 began = end ? host_clock.counter() : 0;
    const u64 least = end && rt_machine_at(began) >= end ? began + host_clock.counter_hz / 500 : 0;
    while (free_running.load(std::memory_order_acquire) && !pool.quit) {
        if (end && (stopped_thread() || (std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire) >= end && (!least || host_clock.counter() >= least)))) break;
        // The frontend's pause (begin_hold): this core's two threads held, nothing run, till play. Running on, they read the time
        // base on through the pause (its anchor the old one till the clock starts again) and, never let go back (tb_seen), stood
        // still as long again after it: the game waited that long with no picture and no sound (the owner in Mirror's Edge,
        // 2026-12-23: the app's menu open 72 s, then 46 s of nothing). Thread 0's core is held by the frames stopping.
        if (!end && free_hold.load(std::memory_order_acquire)) {
            core_hold(w);
            continue;
        }
        if (end) free_steps.fetch_add(1, std::memory_order_relaxed);
        bool ran = false;
        // (The turns' counts and times and the priority census: only with the real-time report, XBOX360_RT_STATS. A turn
        // pays no clock read or count for them otherwise.)
        const bool turn_stats = rt_stats_every != 0;
        const u64 turns_from = turn_stats ? host_clock.counter() : 0;
        for (u32 t = a; t <= b; ++t) {
            const u32 o = t ^ 1;
            // This thread's bell taken before it looks at what rang it: one after that is for its next turn.
            free_bells[t].rung.exchange(0, std::memory_order_seq_cst);
            if (PPC::jit::word_kicks) (void)PPC::jit::leave_asked(threads[t]); // (it looks now at what it was asked for)
            // The other thread runnable at its last turn, or rung since (an interrupt for it, or it was resumed): this one's
            // chunk ends at the slice. Rung while this host thread slept, it is only woken, not kicked (free_wake): this
            // thread, with work of its own by then, had run first and with no end to its chunk but its own timers, the
            // other's interrupt waiting 50 ms and more, or, where this one spun for the other, up to its decrementer's
            // 43 s (2026-12-16: a game started after another, its boot standing 40 s at a time).
            // A quarter slice after its sibling handed the core over at a spin hint: the sibling looks at what it spins on
            // again soon (it may wait on another core's thread, a few microseconds away).
            core_slice_end[w] = a != b && (core_runnable[o] || free_bells[o].rung.load(std::memory_order_seq_cst))
                                    ? host_clock.counter() + (core_spun[o] ? core_slice_ticks / 4 : core_slice_ticks)
                                    : 0;
            // A late frame's turns end by its least too. Its end was rung before its first turn (the timeline already there), the
            // ring and the kick were spent on that turn, and nothing rings again: a thread spinning on the kernel's tick count, its
            // sibling idle, had its next turn end only at a decrementer, 43 s later, the timeline standing at the frame's end all
            // the while (Mirror's Edge's boot where Metal compiled the shaders afresh, 2026-12-23).
            if (const u64 now = host_clock.counter(); least && now < least && late_least)
                core_slice_end[w] = core_slice_end[w] ? std::min(core_slice_end[w], least) : least;
            tls_cpu = &threads[t];
            // Its spin hint hands the core over where the other had work at its last turn and did not end that turn at
            // a spin hint itself (two spinning would trade the core at every round of their loops).
            std::atomic_ref<u8>(threads[t].spin_yield).store(a != b && core_runnable[o] && !core_spun[o] ? 1 : 0, std::memory_order_relaxed);
            const u64 run_before = turn_stats ? perf_run_ticks[t].load(std::memory_order_relaxed) : 0;
            const bool sibling_waits = a != b && core_runnable[o];
            core_runnable[t] = free_turn(threads[t]);
            // The census of the chip's priority hints: this turn's running time under the hint in force at its end.
            if (const u64 ran_ticks = turn_stats ? perf_run_ticks[t].load(std::memory_order_relaxed) - run_before : 0) {
                const u8 hint = std::atomic_ref<u8>(threads[t].smt_priority).load(std::memory_order_relaxed);
                const u32 level = hint == 1 || hint == 6 ? 0 : hint == 3 || hint == 5 || hint == 7 ? 2 : 1;
                smt_ticks[t][level].fetch_add(ran_ticks, std::memory_order_relaxed);
                if (sibling_waits) smt_wait_ticks[t][level].fetch_add(ran_ticks, std::memory_order_relaxed);
            }
            // Its time to its next turn (the guest profile's): the other thread's turn where it has work, else parked.
            free_where[t].store(core_runnable[t] && a != b ? WHERE_SIBLING : 3, std::memory_order_relaxed);
            core_spun[t] = std::atomic_ref<u8>(threads[t].spin_yield).exchange(0, std::memory_order_relaxed) == 2;
            ran = ran || core_runnable[t];
            if (turn_stats && core_runnable[t] && w < CORES) core_turns[w].fetch_add(1, std::memory_order_relaxed);
        }
        core_slice_end[w] = 0;
        if (turn_stats && ran && w < CORES) core_turn_ticks[w].fetch_add(host_clock.counter() - turns_from, std::memory_order_relaxed);
        if (ran) continue;
        free_where[a].store(6, std::memory_order_relaxed);
        if (host_work_one(w)) continue;
        free_where[a].store(3, std::memory_order_relaxed);
        free_where[b].store(3, std::memory_order_relaxed);
        const u64 now = host_clock.counter();
        if (least && std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire) >= end) break; // (late, and nothing to run)
        core_wait(w, idle_poll_ticks && (free_parked[a] || free_parked[b]) ? now + idle_poll_ticks : 0);
        if (end) {
            ++rt_waits;
            rt_wait_ticks += host_clock.counter() - now;
        }
    }
    tls_cpu = nullptr;
    tls_core = -1;
    // Workers' timers disarmed as they leave; the machine's thread keeps its own armed across frames.
    if (!end && core_timer_at[w]) {
        host_clock.disarm();
        core_timer_at[w] = 0;
    }
}

void core::core_hold(u32 w) {
    const auto [a, b] = turns_of(w);
    held_threads.fetch_or((a != b ? 3u : 1u) << a, std::memory_order_acq_rel);
    free_where[a].store(12, std::memory_order_relaxed);
    free_where[b].store(12, std::memory_order_relaxed);
    // Its timer disarmed (the decrementers count time base ticks, which stand still with the machine): armed again at the
    // next turn (free_turn's arm_dec).
    if (core_timer_at[w]) {
        host_clock.disarm();
        core_timer_at[w] = 0;
    }
    // Asleep as core_wait sleeps, so end_hold's ring (free_wake) wakes it; the bells left for the turns after.
    free_bell &ba = free_bells[a], &bb = free_bells[b];
    ba.sleeping.store(1, std::memory_order_seq_cst);
    bb.sleeping.store(1, std::memory_order_seq_cst);
    while (free_hold.load(std::memory_order_seq_cst) && free_running.load(std::memory_order_acquire) && !pool.quit)
        g_cpu_workers.sleep(g_cpu_workers.host);
    ba.sleeping.store(0, std::memory_order_seq_cst);
    bb.sleeping.store(0, std::memory_order_seq_cst);
}

// The kernel's clock alone interrupts the other five threads each millisecond. A thread on a core of its own turn (core_loop)
// left its chain for each, took it at its next turn and entered again; here it is taken at the guard that stopped it. Anything
// else the ask can be for (its core's other thread rung or due, the slice's or the frame's end, the idle loop, a stop) is the
// turn's: false, the ask and the bell as they were.
bool core::asked_in_place(PPC::core &c) {
    const u32 t = c.regs.pir, w = worker_of(t), o = shares_core(t) ? t ^ 1 : t;
    if (!core_mode || t >= THREADS || tls_core != static_cast<int>(w) || tls_cpu != &c || lock_every_turn || jitter_permille) return false;
    // Taken before it looks at what rang them, as core_loop takes them.
    free_bells[t].rung.exchange(0, std::memory_order_seq_cst);
    (void)PPC::jit::leave_asked(c);
    const u64 now = host_clock.counter();
    const auto turn = [&] {
        if (wait_ask[t].load(std::memory_order_relaxed) || (wait_look_at[t] && now >= wait_look_at[t])) return true;
        if (c.stopped || std::atomic_ref<bool>(c.suspended).load(std::memory_order_acquire) || pool.quit || !free_running.load(std::memory_order_acquire) ||
            free_hold.load(std::memory_order_acquire))
            return true;
        if ((o != t && free_bells[o].rung.load(std::memory_order_seq_cst)) || (core_slice_end[w] && now >= core_slice_end[w])) return true;
        if (o != t && park_until[o] && now >= park_until[o]) return true;
        if (const u64 due = o != t ? dec_counter(threads[o]) : ~0ull; due != ~0ull && now >= due) return true;
        if (!w && std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire) >= free_end.load(std::memory_order_acquire)) return true;
        return idle_parking && idle_top_of(c.regs.pc);
    };
    if (turn()) {
        free_bells[t].rung.store(1, std::memory_order_seq_cst);
        PPC::jit::ask_leave(c);
        return false;
    }
    if (dec_local) c.check_live_dec();
    const u32 version = iic.version[t].load(std::memory_order_acquire);
    take_external(c, true);
    iic_seen[t] = version;
    iic_none[t] = iic.deliverable(t) == IIC::VECTOR_NONE;
    if (dec_local && arm_running) arm_dec(c, core_timer_at[w] && now >= core_timer_at[w]);
    ++asked_taken;
    return !c.stopped;
}

u64 core::slept(u32 t, u64 ticks) {
    slept_in_run[t] += ticks;
    return PPC::jit::cycle_tally ? mc_per_tick.floor(ticks) : 0;
}

u64 core::park(u32 t) {
    // An event since this thread last looked: it looks again first (the wait's checks follow).
    const u64 seen = park_events.load(std::memory_order_seq_cst);
    if (seen != park_seen[t]) {
        park_seen[t] = seen;
        ++park_quick[t];
        return 0;
    }
    const u64 from = host_clock.counter();
    if (core_mode) {
        // Three cores: the chain leaves at its next block entry and the thread's turns pass it by
        // (free_turn) until an event or the limit, its core's host thread running the other thread
        // meanwhile; the time is credited as idle (the cycle tally), not here.
        park_began[t] = from;
        park_until[t] = from + park_most;
        parked.fetch_or(1u << t, std::memory_order_seq_cst);
        ci.leave_soon();
        return 0;
    }
    if (PPC::jit::cycle_tally) smt_mark(t, false, from);
    parked.fetch_or(1u << t, std::memory_order_seq_cst);
    if (park_events.load(std::memory_order_seq_cst) == seen) free_wait(t, from + park_most);
    parked.fetch_and(~(1u << t), std::memory_order_seq_cst);
    const u64 to = host_clock.counter();
    if (PPC::jit::cycle_tally) smt_mark(t, true, to);
    park_seen[t] = park_events.load(std::memory_order_seq_cst);
    ++park_sleeps[t];
    park_ticks[t] += to - from;
    if (park_seen[t] == seen) ++park_timeouts[t];
    // The sleep may have taken a ring meant for an interrupt, or ended for the thread's decrementer or a
    // compile queued for it: the chain leaves at its next block entry, and the thread's turn looks.
    ci.leave_soon();
    return slept(t, to - from);
}

u64 core::poll_word(u32 t) const {
    const u8 *p = ram + poll_physical[t];
    u64 v = 0;
    for (u32 k = 0; k < poll_bytes[t]; ++k) v = v << 8 | __atomic_load_n(p + k, __ATOMIC_ACQUIRE);
    return v;
}

// A word another thread polls had a store-conditional: its parked threads wake (the address as the
// reservation holds it; the word's doubleword).
void core::poll_store_wake(u64 ea) {
    const u64 key = ea & ~7ull;
    u32 at = ~0u; // the doubleword in RAM, found where a waiting loop's filter passes it
    for (u32 m = poll_parked.load(std::memory_order_acquire); m; m &= m - 1) {
        const u32 t = static_cast<u32>(std::countr_zero(m));
        if (t < THREADS && ((wait_parked.load(std::memory_order_acquire) >> t) & 1)) {
            // A waiting loop's (wait_begin). Its words by their places in their pages first (the reservation's address is not
            // the physical one), then, for the few that pass, by where they are in RAM.
            if (!(wait_lines[t].load(std::memory_order_acquire) & wait_loop::line_bit(ea))) continue;
            if (at == ~0u) {
                const translation tr = tls_cpu ? translate(ea, access::read) : translation{translation::kind::fault};
                at = tr.what == translation::kind::ram ? static_cast<u32>(tr.physical >> 3) : ~0u - 1;
            }
            const u32 count = std::min<u32>(wait_key_count[t].load(std::memory_order_relaxed), wait_loop::MOST_WORDS);
            for (u32 n = 0; n < count; ++n)
                if (wait_keys[t][n].load(std::memory_order_relaxed) == at) {
                    wait_touched.fetch_or(1u << t, std::memory_order_seq_cst);
                    free_wake(t);
                    break;
                }
            continue;
        }
        if (t < THREADS && poll_watch[t].load(std::memory_order_acquire) == key) {
            poll_store_wakes.fetch_add(1, std::memory_order_relaxed);
            free_wake(t);
        }
    }
}

bool core::wait_holds(u32 t) const {
    const wait_loop &w = wait_loops[t];
    if (!w.holds(ram)) return false;
    // A page a resolve is kept for on the GPU since: RAM is behind it, and the loop's own load brings it in.
    if (kept_count.load(std::memory_order_acquire))
        for (u32 n = 0; n < w.count; ++n)
            if (kept_page(w.words[n].physical)) return false;
    return true;
}

void core::park_drop(u32 t) {
    const u32 bit = 1u << t;
    parked.fetch_and(~bit, std::memory_order_seq_cst);
    if (wait_parked.fetch_and(~bit, std::memory_order_seq_cst) & bit) poll_parked.fetch_and(~bit, std::memory_order_seq_cst);
    else if (poll_parked.fetch_and(~bit, std::memory_order_seq_cst) & bit) poll_watch[t].store(~0ull, std::memory_order_relaxed);
    yield_parked.fetch_and(~bit, std::memory_order_seq_cst);
    park_until[t] = take_wait[t] = 0;
    park_seen[t] = park_events.load(std::memory_order_seq_cst);
}

// Thread c, between its chunks or in its loop's own call: looked at, and parked where it can only wait (false: it runs on).
bool core::wait_park(PPC::core &c, u64 now, u32 most) {
    const u32 t = c.regs.pir;
    // The kernel's idle loop is idle_parked's: parked there until an interrupt, with no looks at its byte, and known by its
    // words, which a call over one would spoil.
    if (idle_parking && idle_top_of(c.regs.pc)) return false;
    wait_loop &w = wait_loops[t];
    ++wait_looks[t];
    const wait_loop::memory where{this, ram,
                                  [](void *self, u64 ea, bool write, bool fetch, u32 &physical) {
                                      auto &m = *static_cast<core *>(self);
                                      const translation at = m.translate(ea, write ? access::write : fetch ? access::fetch : access::read);
                                      if (at.what != translation::kind::ram || at.page_bytes < 0x1000 || (at.physical & 0xfff) || at.physical + 0x1000 > RAM_SIZE)
                                          return false;
                                      if (write && !at.writable) return false;
                                      physical = static_cast<u32>(at.physical);
                                      return !m.kept_page(physical); // (its bytes still the GPU's)
                                  },
                                  [](void *self, u32 word, u32 &number) -> u32 {
                                      auto &m = *static_cast<core *>(self);
                                      const u32 n = (word & 0x03ffffffu) - WAIT_CALL_BASE;
                                      if (n >= m.wait_site_count.load(std::memory_order_acquire) || m.wait_sites[n].retired.load(std::memory_order_relaxed)) return 0;
                                      number = n;
                                      return m.wait_sites[n].displaced;
                                  }};
    if (!w.look(c, where, most)) {
        const std::lock_guard held(wait_lock);
        if (wait_refusals.size() < 256 || wait_refusals.contains(w.refused_op)) ++wait_refusals[w.refused_op];
        return false;
    }
    // The watch up first, then the bytes looked at once more: a store from here on rings the thread or is seen.
    const u32 bit = 1u << t;
    for (u32 n = 0; n < w.count; ++n) wait_keys[t][n].store(w.words[n].physical >> 3, std::memory_order_relaxed);
    wait_key_count[t].store(w.count, std::memory_order_relaxed);
    wait_lines[t].store(w.lines, std::memory_order_seq_cst);
    wait_touched.fetch_and(~bit, std::memory_order_seq_cst);
    wait_parked.fetch_or(bit, std::memory_order_seq_cst);
    poll_parked.fetch_or(bit, std::memory_order_seq_cst); // (native code's store-conditionals look at this one)
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (!wait_holds(t)) {
        poll_parked.fetch_and(~bit, std::memory_order_seq_cst);
        wait_parked.fetch_and(~bit, std::memory_order_seq_cst);
        return false;
    }
    if (w.sited) {
        wait_site &s = wait_sites[w.sited - 1];
        if (w.steps > s.steps.load(std::memory_order_relaxed)) s.steps.store(w.steps, std::memory_order_relaxed);
    }
    wait_at_site[t] = w.sited ? w.sited : w.site.found ? wait_site_install(w) : 0;
    wait_pc[t] = c.regs.pc;
    wait_tries[t] = 0;
    wait_look_at[t] = 0;
    wait_parked_at[t].store(now, std::memory_order_relaxed);
    park_began[t] = now;
    poll_limit[t] = now + poll_most;
    park_until[t] = std::min(poll_limit[t], now + poll_check);
    if (PPC::jit::cycle_tally && !tally_idle_since[t]) {
        std::atomic_ref<u64>(tally_idle_since[t]).store(now, std::memory_order_release);
        if (smt_running[t]) smt_mark(t, false, now);
    }
    return true;
}

// A watchpoint's hit, on the vCPU's thread outside the VM, before the access: its guest pc (a native
// code site's, else the interpreter's instruction on this thread) and the doubleword there.
void core::hw_watch_hit(void *opaque, unsigned vcpu, u64 pc, u64 address, bool write) {
    auto &m = *static_cast<core *>(opaque);
    auto &w = m.hw_watch;
    u64 guest = 0;
    const bool native = m.ci.guest_pc_at(pc, guest);
    const PPC::core *c = tls_cpu;
    if (!native && c) guest = c->cia;
    const std::lock_guard held(w.lock);
    if (w.off) return;
    u64 physical = ~0ull;
    if (u32 at{}; PPC::host_mmu::watched_physical(address, at, w.unplaced)) physical = at;
    // XBOX360_HW_WATCH_GUARDED=1: only writes to the page while a resolve kept on the GPU holds it (its mappings
    // revoked: none should get there but the release itself), the rest let by unprinted and outside the budget.
    static const bool guarded_only = test_env("XBOX360_HW_WATCH_GUARDED") != nullptr;
    if (guarded_only) {
        static u64 free_writes = 0;
        if (!write || physical == ~0ull || !m.kept_page(static_cast<u32>(physical))) {
            ++free_writes;
            return;
        }
        static u32 lines = 0;
        if (lines++ < 200)
            std::fprintf(stderr, "[hw watch] WHILE GUARDED: frame %llu, %.2f ms: vcpu %u thread %d, guest pc %08llx (%s), host pc %#llx, at %08llx by the view %#llx; "
                                 "%llu writes let by before\n", static_cast<unsigned long long>(m.frames), 1e3 * static_cast<double>(m.host_clock.counter()) / static_cast<double>(m.host_clock.counter_hz), vcpu, c ? static_cast<int>(c->regs.pir) : -1,
                         static_cast<unsigned long long>(guest), native ? "native code" : c ? "interpreter" : "no guest thread", static_cast<unsigned long long>(pc),
                         static_cast<unsigned long long>(physical), static_cast<unsigned long long>(address), static_cast<unsigned long long>(free_writes));
    }
    // No guest thread on this vCPU (the emulator's own work): counted apart, outside the budget.
    if (!native && !c) {
        ++w.own;
        return;
    }
    u8 before[8]{};
    if (physical != ~0ull && m.ram) std::memcpy(before, m.ram + (physical & ~7ull), 8);
    ++w.hits;
    const bool first = !w.by_pc.count(guest);
    auto &counts = w.by_pc[guest];
    ++counts[write ? 1 : 0];
    // A guest pc's first hit: its code around it, read through the hitting thread's own translation
    // (the thread stopped at the access: its state as it ran), and its registers.
    if (first && c && w.by_pc.size() <= 64) {
        std::fprintf(stderr, "[hw watch] guest pc %08llx's code (thread %u, msr %016llx):\n", static_cast<unsigned long long>(guest),
                     static_cast<unsigned>(c->regs.pir), static_cast<unsigned long long>(c->regs.msr));
        for (u64 ea = guest - 4 * 40; ea <= guest + 4 * 12; ea += 4) {
            const translation tr = m.translate(ea, access::fetch);
            if (tr.what != translation::kind::ram || tr.physical + 4 > RAM_SIZE) {
                std::fprintf(stderr, "[hw watch]   %08llx (does not translate)\n", static_cast<unsigned long long>(ea));
                continue;
            }
            const u8 *b = m.ram + tr.physical;
            const u32 op = u32{b[0]} << 24 | u32{b[1]} << 16 | u32{b[2]} << 8 | b[3];
            char text[80];
            PPC::disassemble(op, ea, text, sizeof text);
            std::fprintf(stderr, "[hw watch]   %s%08llx %08x %s\n", ea == guest ? ">" : " ", static_cast<unsigned long long>(ea), op, text);
        }
    }
    // Each pc's first 8 hits; XBOX360_HW_WATCH_ALL=1: every hit, with the guest's software thread (the
    // KTHREAD its processor control region names at PCR+0x100, r13 the PCR) and its LR (as last
    // stored: native code may hold a newer one in a host register).
    static const bool every = test_env("XBOX360_HW_WATCH_ALL") != nullptr;
    u32 kthread = 0;
    if (every && c) {
        const translation tr = m.translate(static_cast<u32>(c->regs.gpr[13]) + 0x100u, access::read);
        if (tr.what == translation::kind::ram && tr.physical + 4 <= RAM_SIZE) {
            const u8 *b = m.ram + tr.physical;
            kthread = u32{b[0]} << 24 | u32{b[1]} << 16 | u32{b[2]} << 8 | b[3];
        }
    }
    // With every hit: each guest thread's first hit from each caller (its LR), its back chain (from r1
    // as last stored: native code's frames above it hold).
    static std::set<std::pair<u32, u32>> chained;
    const bool chain = every && c && kthread && chained.emplace(kthread, static_cast<u32>(c->regs.lr)).second && chained.size() <= 64;
    if (counts[0] + counts[1] <= 8 || every)
        std::fprintf(stderr,
                     "[hw watch] vcpu %u thread %d %s at guest pc %08llx (%s, host pc %#llx): physical %08llx, its doubleword before "
                     "%02x%02x%02x%02x %02x%02x%02x%02x; kthread %08x lr %08llx\n",
                     vcpu, c ? static_cast<int>(c->regs.pir) : -1, write ? "write" : "read", static_cast<unsigned long long>(guest),
                     native ? "native code" : "interpreter", static_cast<unsigned long long>(pc), static_cast<unsigned long long>(physical),
                     before[0], before[1], before[2], before[3], before[4], before[5], before[6], before[7], kthread,
                     c ? static_cast<unsigned long long>(c->regs.lr) : 0ull);
    if (chain) m.print_back_chain(c->regs.gpr[1]);
    if (w.hits >= w.budget) {
        w.off = true;
        PPC::host_mmu::unwatch();
        std::fprintf(stderr, "[hw watch] %llu hits: the watchpoints cleared\n", static_cast<unsigned long long>(w.hits));
    }
}
