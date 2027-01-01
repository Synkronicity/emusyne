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
