void core::note_event() {
    park_events.fetch_add(1, std::memory_order_seq_cst);
    // Each parked thread rung once: the first event ends its park.
    if (parked.load(std::memory_order_seq_cst))
        for (u32 m = parked.exchange(0, std::memory_order_seq_cst); m; m &= m - 1) free_wake(static_cast<u32>(std::countr_zero(m)));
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
