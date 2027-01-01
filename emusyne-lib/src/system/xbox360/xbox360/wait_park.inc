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

// The park's host call put over the place a look found on its loop (wait_loop::site). False where it cannot be: every number
// used, the place taken out before, or its word no longer the one the look read.
u32 core::wait_site_install(const wait_loop &w) {
    const std::lock_guard held(wait_lock);
    u32 n = 0;
    const u32 count = wait_site_count.load(std::memory_order_relaxed);
    while (n < count && wait_sites[n].ea != w.site.ea) ++n;
    if (n == WAIT_SITES || (n < count && wait_sites[n].retired.load(std::memory_order_relaxed)) || idle_top_of(w.site.ea)) return 0;
    u8 *p = ram + w.site.physical;
    if ((u32{p[0]} << 24 | u32{p[1]} << 16 | u32{p[2]} << 8 | p[3]) != w.site.op) return 0;
    wait_site &s = wait_sites[n];
    s.ea = w.site.ea;
    s.physical = w.site.physical;
    s.displaced = w.site.op;
    s.steps.store(w.steps, std::memory_order_relaxed);
    // Known before any thread can meet the word.
    if (n == count) wait_site_count.store(count + 1, std::memory_order_release);
    __atomic_store_n(reinterpret_cast<u32 *>(p), __builtin_bswap32(PPC::HOST_CALL | (WAIT_CALL_BASE + n)), __ATOMIC_RELEASE);
    ci.invalidate_word(static_cast<u32>(w.site.physical));
    char text[64];
    PPC::disassemble(s.displaced, s.ea, text, sizeof text);
    if (n < 24)
        std::fprintf(stderr, "[xbox360] waiting loop %u: the loop through %08llx (a round of %u instructions) parks its thread at %08llx (%s) while it only waits\n",
                     n, static_cast<unsigned long long>(w.at), w.steps, static_cast<unsigned long long>(s.ea), text);
    report_unmodelled("xbox360 waiting loop", "a loop that leaves its registers and memory as they were parks its thread until a byte it read or stored "
                                              "differs or an interrupt comes (found by running a round aside; a host call over one instruction: XBOX360_WAIT_LOOPS)");
    return n + 1;
}

void core::wait_site_retire(u32 n) {
    const std::lock_guard held(wait_lock);
    wait_site &s = wait_sites[n];
    if (s.retired.exchange(true, std::memory_order_acq_rel)) return;
    u8 *p = ram + s.physical;
    if ((u32{p[0]} << 24 | u32{p[1]} << 16 | u32{p[2]} << 8 | p[3]) == (PPC::HOST_CALL | (WAIT_CALL_BASE + n))) {
        __atomic_store_n(reinterpret_cast<u32 *>(p), __builtin_bswap32(s.displaced), __ATOMIC_RELEASE);
        ci.invalidate_word(static_cast<u32>(s.physical));
    }
    std::fprintf(stderr, "[xbox360] waiting loop %u at %08llx taken out: met %llu times, parked %llu times, %.0f ms\n", n, static_cast<unsigned long long>(s.ea),
                 static_cast<unsigned long long>(s.hits.load(std::memory_order_relaxed)), static_cast<unsigned long long>(s.parks.load(std::memory_order_relaxed)),
                 static_cast<double>(s.ticks.load(std::memory_order_relaxed)) * 1e3 / static_cast<double>(host_clock.counter_hz));
}

// A waiting loop's own call: the instruction it displaced, then the look; a thread that only waits stops here, at the call
// (met again as it goes on: the instruction once more, to the same effect, and the next look).
bool core::wait_call(PPC::core &c, u32 n, u64 &cycles) {
    cycles = 0;
    if (n >= wait_site_count.load(std::memory_order_acquire)) return false;
    wait_site &s = wait_sites[n];
    PPC::decode(s.displaced)->exec(c, s.displaced);
    const u32 t = c.regs.pir;
    if (!wait_loops_on || s.retired.load(std::memory_order_relaxed) || !free_running.load(std::memory_order_relaxed) || &cpu() != &c || t >= THREADS ||
        c.regs.pc != c.next_address(s.ea + 4))
        return true;
    // Parked already, and here again before its chain left (the interpreter's): no second look.
    if ((wait_parked.load(std::memory_order_relaxed) >> t) & 1) {
        c.regs.pc = s.ea;
        ci.leave_soon();
        return true;
    }
    if (const u64 hits = s.hits.fetch_add(1, std::memory_order_relaxed) + 1; !(hits & 0xffff)) {
        // Under 2 us parked a meeting (131 ms over the 65,536): the call costs about what it saves.
        const u64 ticks = s.ticks.load(std::memory_order_relaxed);
        if (ticks - s.ticks_then.exchange(ticks, std::memory_order_relaxed) < host_clock.counter_hz * 0x10000 / 500'000) {
            wait_site_retire(n);
            return true;
        }
    }
    const u64 now = host_clock.counter();
    if (now < wait_quiet_until[t]) return true;
    if (!wait_park(c, now, 4 * s.steps.load(std::memory_order_relaxed) + 64)) {
        wait_quiet_until[t] = now + ((host_clock.counter_hz / 40'000) << wait_quiet_shift[t]);
        wait_quiet_shift[t] = static_cast<u8>(std::min<u32>(wait_quiet_shift[t] + 1u, 6u));
        return true;
    }
    wait_quiet_shift[t] = 0;
    s.parks.fetch_add(1, std::memory_order_relaxed);
    wait_at_site[t] = n + 1;
    wait_pc[t] = c.regs.pc = s.ea;
    ci.leave_soon();
    return true;
}

// Thread c, at its turn with no interrupt to take: parked if where it stands is a loop it can only wait in.
bool core::wait_begin(PPC::core &c) {
    const u32 t = c.regs.pir;
    const u64 now = host_clock.counter();
    // Asked (wait_round): its interrupts land in one place. The one that brought the question is most likely being handled
    // now, so the looks begin a little later (40, 120, 280, 600 and 1240 us).
    if (wait_ask[t].exchange(0, std::memory_order_relaxed) && !wait_look_at[t]) {
        wait_from_ask[t] = true;
        wait_look_soon(t, now, 5, 40);
    }
    if (!wait_look_at[t] || now < wait_look_at[t]) return false;
    wait_look_at[t] = 0;
    if (wait_park(c, now, wait_loop::MOST_STEPS)) {
        if (wait_from_ask[t]) wait_nots[t][(wait_asked_for[t].load(std::memory_order_relaxed) >> 2) & 31].shift.store(0, std::memory_order_relaxed);
        return true;
    }
    if (wait_tries[t] > 1) {
        --wait_tries[t];
        wait_delay[t] *= 2;
        wait_look_at[t] = now + wait_delay[t];
        return false;
    }
    wait_tries[t] = 0;
    if (!wait_from_ask[t]) return false;
    // Asked, and never found in such a loop: its address left alone 4 ms, then twice as long each time, a quarter of a second
    // at most.
    const u64 pc = wait_asked_for[t].load(std::memory_order_relaxed);
    wait_not &no = wait_nots[t][(pc >> 2) & 31];
    const u32 shift = no.pc.load(std::memory_order_relaxed) == pc ? std::min(no.shift.load(std::memory_order_relaxed) + 1, 6u) : 0;
    no.pc.store(pc, std::memory_order_relaxed);
    no.shift.store(shift, std::memory_order_relaxed);
    no.until.store(now + ((host_clock.counter_hz / 250) << shift), std::memory_order_release);
    return false;
}

// The threads whose interrupts keep landing on the same few addresses, asked to look whether they only wait (the timeline's
// thread, once a millisecond: the kernel's clock interrupts every thread about that often).
void core::wait_round() {
    if (!wait_loops_on || !free_running.load(std::memory_order_acquire)) return;
    const u64 now = host_clock.counter();
    if (now < wait_round_at) return;
    wait_round_at = now + host_clock.counter_hz / 1000;
    for (u32 t = 0; t < THREADS; ++t) {
        wait_sample &s = wait_samples[t];
        u64 taken = 0;
        for (const auto &n : irq_taken[t]) taken += n.load(std::memory_order_relaxed);
        if (taken == s.taken) continue;
        s.taken = taken;
        if ((wait_parked.load(std::memory_order_relaxed) >> t) & 1) continue;
        // Parked in the last 4 ms: its loop's own call or its timed looks have it in hand.
        if (const u64 at = wait_parked_at[t].load(std::memory_order_relaxed); at && now - at < host_clock.counter_hz / 250) continue;
        const u64 pc = std::atomic_ref<u64>(threads[t].regs.srr0).load(std::memory_order_relaxed);
        if (idle_parking && idle_top_of(pc)) continue;
        const bool again = std::find(s.pcs.begin(), s.pcs.end(), pc) != s.pcs.end();
        s.pcs[s.next++ % s.pcs.size()] = pc;
        if (!again) continue;
        const wait_not &no = wait_nots[t][(pc >> 2) & 31];
        if (no.pc.load(std::memory_order_relaxed) == pc && now < no.until.load(std::memory_order_acquire)) continue;
        wait_asked_for[t].store(pc, std::memory_order_relaxed);
        wait_ask[t].store(1, std::memory_order_relaxed);
        free_wake(t);
    }
}

// The GPU wrote memory the CPU can see (a fence, its read pointer): the threads waiting in a loop look at their bytes.
void core::wait_gpu_wrote() {
    for (u32 m = wait_parked.load(std::memory_order_seq_cst); m; m &= m - 1) free_wake(static_cast<u32>(std::countr_zero(m)));
}

void core::wait_report() const {
    u64 parks = 0, looks = 0;
    for (u32 t = 0; t < THREADS; ++t) parks += wait_parks[t], looks += wait_looks[t];
    if (!looks) return;
    const double hz = static_cast<double>(host_clock.counter_hz);
    std::fprintf(stderr, "[xbox360] waiting loops: %llu looks, %llu parks; by thread", static_cast<unsigned long long>(looks), static_cast<unsigned long long>(parks));
    for (u32 t = 0; t < THREADS; ++t)
        std::fprintf(stderr, " t%u %.1f s (%llu parks, %llu looks)", t, static_cast<double>(wait_ticks[t]) / hz, static_cast<unsigned long long>(wait_parks[t]),
                     static_cast<unsigned long long>(wait_looks[t]));
    std::fprintf(stderr, "\n");
    std::vector<std::pair<u64, wait_count>> loops(wait_counts.begin(), wait_counts.end());
    std::sort(loops.begin(), loops.end(), [](const auto &a, const auto &b) { return a.second.ticks > b.second.ticks; });
    for (size_t n = 0; n < std::min<size_t>(loops.size(), 12); ++n) {
        const auto &[at, k] = loops[n];
        std::fprintf(stderr, "[xbox360]   loop %08llx: %llu parks, %.1f s, longest %.0f us; ended by a change %llu, an interrupt %llu, the limit %llu, else %llu\n",
                     static_cast<unsigned long long>(at), static_cast<unsigned long long>(k.parks), static_cast<double>(k.ticks) / hz, static_cast<double>(k.longest) * 1e6 / hz,
                     static_cast<unsigned long long>(k.changed), static_cast<unsigned long long>(k.interrupted), static_cast<unsigned long long>(k.limit),
                     static_cast<unsigned long long>(k.other));
    }
    for (u32 n = 0; n < wait_site_count.load(std::memory_order_relaxed); ++n) {
        const wait_site &k = wait_sites[n];
        std::fprintf(stderr, "[xbox360]   its own call %u at %08llx: met %llu times, parked %llu times, %.1f s%s\n", n, static_cast<unsigned long long>(k.ea),
                     static_cast<unsigned long long>(k.hits.load(std::memory_order_relaxed)), static_cast<unsigned long long>(k.parks.load(std::memory_order_relaxed)),
                     static_cast<double>(k.ticks.load(std::memory_order_relaxed)) / hz, k.retired.load(std::memory_order_relaxed) ? ", taken out" : "");
    }
    std::vector<std::pair<u32, u64>> refused(wait_refusals.begin(), wait_refusals.end());
    std::sort(refused.begin(), refused.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
    std::fprintf(stderr, "[xbox360]   looks that found none, by the instruction that says so:");
    for (size_t n = 0; n < std::min<size_t>(refused.size(), 10); ++n) {
        char text[64] = "did not come round";
        if (refused[n].first) PPC::disassemble(refused[n].first, 0, text, sizeof text);
        std::fprintf(stderr, " %s%s %llu", n ? "; " : "", text, static_cast<unsigned long long>(refused[n].second));
    }
    std::fprintf(stderr, "\n");
}
