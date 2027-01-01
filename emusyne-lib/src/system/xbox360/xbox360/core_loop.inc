// The hypervisor's SHA-1 (xbox360_patches.h): its state and bytes read through the thread's own
// translation (its keyed and real-mode views), in place; the state copied out and back (it may lie
// across two pages). Where any of it is not RAM, or the bytes overlap the state, the displaced mflr
// r12 runs and the guest's own code goes on.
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

void core::core_wait(u32 w, u64 until) {
    const auto [a, b] = turns_of(w);
    free_bell &ba = free_bells[a], &bb = free_bells[b];
    // A ring of either since they were last looked at: they look again first. The bells stay as they are, for each one's turn to
    // take (core_loop): cleared here, the second thread's was lost to the first one's turn, which then had no end, and where the
    // first spun for the second (the kernel's rendezvous) both stood until its decrementer ran out, 43 s later (one boot in
    // eight of a game's, 2026-12-22).
    if (ba.rung.load(std::memory_order_seq_cst) || bb.rung.load(std::memory_order_seq_cst)) return;
    for (u32 t = a; t <= b; ++t) {
        if (const u64 d = dec_counter(threads[t]); d != ~0ull && (!until || d < until)) until = d;
        if (park_until[t] && (!until || park_until[t] < until)) until = park_until[t];
    }
    const auto done = [&] {
        return ba.rung.load(std::memory_order_seq_cst) || bb.rung.load(std::memory_order_seq_cst) || !free_running.load(std::memory_order_acquire) ||
               pool.quit || (until && host_clock.counter() >= until) || ci.work_waiting() ||
               (!helper_thread && work.waiting.load(std::memory_order_acquire));
    };
    if (until && until != core_timer_at[w]) {
        host_clock.arm(until);
        core_timer_at[w] = until;
    }
    // A wait that ends with a yield's park (XBOX360_YIELD_NOW_US, XBOX360_YIELD_US), before either decrementer, may end
    // late: the host's sleep then takes the whole wait on its timer. A precise sleep on HVF ends its timer 60 us early
    // and spins the rest out, a quarter of a 200 us park and more; the park's end is no deadline of the game's.
    // XBOX360_YIELD_LAX=0: precise, as before.
    // So does one that ends with any other park's look or limit (the poll park's and the waiting loop's look at their
    // bytes every 100 us, the GPU wait's limit): none is a deadline of the game's either, and a look every 100 us with
    // 60 us of each spun left such a park mostly spinning (Ridge Racer 6 1.36 -> 0.75 cores, Call of Duty 2 1.42 ->
    // 1.01, Mirror's Edge 1.20 -> 0.97, the same rates). XBOX360_PARK_LAX=0: those precise, as before.
    bool lax = false;
    if (until && (yield_lax || park_lax) && g_cpu_workers.lax_sleep) {
        const u32 timed = yield_parked.load(std::memory_order_relaxed);
        for (u32 t = a; t <= b; ++t) lax = lax || (park_until[t] == until && ((timed >> t) & 1 ? yield_lax : park_lax));
        for (u32 t = a; t <= b; ++t) lax = lax && dec_counter(threads[t]) > until;
    }
    ba.sleeping.store(1, std::memory_order_seq_cst);
    bb.sleeping.store(1, std::memory_order_seq_cst);
    late_slept[a].store(host_clock.counter(), std::memory_order_relaxed);
    late_slept[b].store(host_clock.counter(), std::memory_order_relaxed);
    if (lax) g_cpu_workers.lax_sleep(g_cpu_workers.host, true);
    while (!done()) g_cpu_workers.sleep(g_cpu_workers.host);
    if (lax) g_cpu_workers.lax_sleep(g_cpu_workers.host, false);
    // Before either's bell is looked at again (core_loop): a ringer that still saw them asleep only wakes.
    ba.sleeping.store(0, std::memory_order_seq_cst);
    bb.sleeping.store(0, std::memory_order_seq_cst);
}

void core::core_arm(u32 w, bool fired) {
    const auto [a, b] = turns_of(w);
    u64 at = std::min(dec_counter(threads[a]), dec_counter(threads[b]));
    if (core_slice_end[w]) at = std::min(at, core_slice_end[w]);
    // The next look at whether a thread only waits (wait_look_at) is the running thread's alone: the other's is taken at its own
    // turn, and one in the idle loop, stopped or suspended takes none. Counted for both, a look past due set the timer in the
    // past again at every guard, and the running thread got nowhere (Call of Duty 2: 106 million of 109 million settings, no
    // picture from frame 2,900 on).
    for (u32 t = a; t <= b; ++t) {
        if (park_until[t]) at = std::min(at, park_until[t]);
        else if (wait_look_at[t] && tls_cpu == &threads[t]) at = std::min(at, wait_look_at[t]);
    }
    if (at == ~0ull || (at == core_timer_at[w] && !fired)) return;
    host_clock.arm(at);
    core_timer_at[w] = at;
}
