// At a zero-length yield (KeDelayExecutionThread's host call): the return addresses on the back chain
// (the yield's caller, and five frames above), each in the title's image looked at once; one that is a
// polling loop's (poll_loop_words) gets the poll park's host call over its load.
void core::poll_find(PPC::core &c) {
    if (!ram) return;
    const auto word = [&](u64 ea, u32 &value) {
        const translation t = translate(ea, access::read);
        if (t.what == translation::kind::fault) return false;
        const u8 *p = bytes_at(t, 4, false);
        if (!p) return false;
        value = (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
        return true;
    };
    std::array<u64, 6> returns{};
    u32 count = 0;
    returns[count++] = static_cast<u32>(c.regs.lr);
    u64 frame = static_cast<u32>(c.regs.gpr[1]);
    while (count < returns.size()) {
        u32 caller = 0, saved = 0;
        if (!word(frame, caller) || !caller || caller <= frame || caller - frame > 0x10000 || !word(caller - 8, saved)) break;
        returns[count++] = saved;
        frame = caller;
    }
    for (u32 i = 0; i < count; ++i) {
        const u64 ra = returns[i];
        if (ra < 0x82000000ull || ra >= 0xa0000000ull || (ra & 3)) continue; // the title's image only
        {
            const std::lock_guard held(poll_lock);
            if (std::find(poll_looked.begin(), poll_looked.end(), ra) != poll_looked.end()) continue;
            if (poll_looked.size() >= 4096) return;
            poll_looked.push_back(ra);
        }
        u32 w[4];
        bool read = true;
        for (u32 k = 0; k < 4 && read; ++k) read = word(ra - 4 + 4 * k, w[k]);
        if (!read || !poll_loop_words(w[0], w[1], w[2], w[3], ra)) continue;
        const translation t = translate(ra, access::read);
        if (t.what != translation::kind::ram || t.physical + 4 > RAM_SIZE) continue;
        const u32 n = poll_count.load(std::memory_order_relaxed);
        if (n >= POLL_SITES) return;
        // Pure: no call (bl, bcl, bclrl, bcctrl) from the loop's head to the yield's call.
        const i64 bd = static_cast<i16>(w[3] & 0xfffc);
        const u64 head = ra + 8 + static_cast<u64>(bd);
        bool pure = true;
        for (u64 at = head; at < ra - 4 && pure; at += 4) {
            u32 x = 0;
            if (!word(at, x)) { pure = false; break; }
            const u32 op = x >> 26;
            if ((op == 18 || op == 16) && (x & 1)) pure = false;
            if (op == 19 && (x & 1) && (((x >> 1) & 0x3ff) == 16 || ((x >> 1) & 0x3ff) == 528)) pure = false;
        }
        poll_site &site = poll_sites[n];
        site.ea = ra;
        site.displaced = w[1];
        site.compare = w[2];
        site.branch = w[3];
        site.pure = pure;
        poll_count.store(n + 1, std::memory_order_release);
        const u32 call = PPC::HOST_CALL | (POLL_CALL_BASE + n);
        __atomic_store_n(reinterpret_cast<u32 *>(ram + t.physical), __builtin_bswap32(call), __ATOMIC_RELEASE);
        ci.invalidate_word(static_cast<u32>(t.physical));
        char load[64], compare[64], branch[64];
        PPC::disassemble(w[1], ra, load, sizeof load);
        PPC::disassemble(w[2], ra + 4, compare, sizeof compare);
        PPC::disassemble(w[3], ra + 8, branch, sizeof branch);
        std::fprintf(stderr, "[xbox360] poll park %u: the loop at %08llx (%s; %s; %s), %s, after a yield %u frames up, parks until its word changes\n",
                     n, static_cast<unsigned long long>(ra), load, compare, branch, pure ? "nothing else called in it" : "other calls in it", i);
        report_unmodelled("xbox360 poll park", "a polling loop after a yield parks its thread until a store to its word, an event or a change "
                                               "of the word (found by its yield, a host call over its load: XBOX360_POLL_PARK)");
    }
}

// The poll park's host call over site `n`'s load: the load as the loop's own; then, straight after this
// thread's zero-length yield on the same stack, where the loop would go round again, the thread parks
// until the word has a store-conditional, an event comes, the word changes or the limit; the load again.
bool core::poll_call(PPC::core &c, u32 n, u64 &cycles) {
    cycles = 0;
    if (n >= poll_count.load(std::memory_order_acquire)) return false;
    const poll_site &s = poll_sites[n];
    if (PPC::native_host_call) {
        // From native code: where the displaced load would raise a storage exception (a page not mapped yet), it is
        // not run here (the throw cannot pass native code: Mass Effect 2's abort at frame ~5,300); the interpreter
        // runs the call again and takes the exception.
        const u32 base = (s.displaced >> 16) & 31;
        const i64 disp = (s.displaced >> 26) == 58 ? static_cast<i16>(s.displaced & 0xfffc) : static_cast<i16>(s.displaced & 0xffff);
        if (translate(c.next_address((base ? c.regs.gpr[base] : 0) + static_cast<u64>(disp)), access::read).what == translation::kind::fault)
            return false;
    }
    PPC::decode(s.displaced)->exec(c, s.displaced);
    const u32 th = c.regs.pir;
    if (!poll_park || !free_running.load(std::memory_order_relaxed) || &cpu() != &c || th >= THREADS || c.regs.pc != s.ea + 4)
        return true;
    const u64 now = host_clock.counter();
    const u64 sp = c.regs.gpr[1];
    const bool after_yield = poll_yield_at[th] && now - poll_yield_at[th] < poll_recent && sp > poll_yield_sp[th] &&
                             sp - poll_yield_sp[th] < 0x4000;
    poll_yield_at[th] = 0;
    if (!after_yield || !poll_goes_round(c, s.compare, s.branch)) return true;
    const u32 bytes = poll_load_bytes(s.displaced);
    const u32 rb = (s.displaced >> 16) & 31;
    const i64 d = (s.displaced >> 26) == 58 ? static_cast<i16>(s.displaced & 0xfffc) : static_cast<i16>(s.displaced & 0xffff);
    const u64 ea = c.next_address(c.regs.gpr[rb] + static_cast<u64>(d));
    const translation t = translate(ea, access::read);
    if (t.what != translation::kind::ram || t.physical + bytes > RAM_SIZE || (t.physical & (bytes - 1))) return true;
    const u8 *p = ram + t.physical;
    const auto value = [&] {
        u64 v = 0;
        for (u32 k = 0; k < bytes; ++k) v = v << 8 | __atomic_load_n(p + k, __ATOMIC_ACQUIRE);
        return v;
    };
    const u64 seen = park_events.load(std::memory_order_seq_cst);
    const u32 bit = 1u << th;
    if (core_mode) {
        // Three cores: no sleep here (its core's other thread runs on this host thread). The thread's turns pass it by (free_turn)
        // until the word changes (a store-conditional to it wakes it at once; anything else is seen at its next look, every
        // poll_check), an event comes or poll_most passes; then the load runs again, so the loop reads the word as it is. Mirror's
        // Edge's main thread, waiting on its workers' job counter through Sleep(0), had kept a host core busy (the park was six's
        // only: it slept the host thread).
        const u32 rt = (s.displaced >> 21) & 31;
        const u64 loaded = bytes == 8 ? c.regs.gpr[rt] : c.regs.gpr[rt] & ((1ull << (8 * bytes)) - 1);
        poll_physical[th] = t.physical;
        poll_bytes[th] = bytes;
        poll_site_of[th] = n;
        poll_watch[th].store(ea & ~7ull, std::memory_order_seq_cst);
        poll_parked.fetch_or(bit, std::memory_order_seq_cst);
        // Taken after the watch is up (a store-conditional from now on wakes it), and the park only if it is still what the loop
        // read: changed in between, the loop goes on.
        poll_initial[th] = value();
        if (poll_initial[th] != loaded) {
            poll_parked.fetch_and(~bit, std::memory_order_seq_cst);
            poll_watch[th].store(~0ull, std::memory_order_relaxed);
            return true;
        }
        park_seen[th] = seen;
        park_began[th] = now;
        poll_limit[th] = now + poll_most;
        park_until[th] = std::min(poll_limit[th], now + poll_check);
        parked.fetch_or(bit, std::memory_order_seq_cst);
        c.regs.pc = s.ea; // this call again at its next turn: the load, and no park (its yield has been looked at)
        ci.leave_soon();
        cycles = 0;
        return true;
    }
    poll_watch[th].store(ea & ~7ull, std::memory_order_seq_cst);
    if (PPC::jit::cycle_tally) smt_mark(th, false, now);
    parked.fetch_or(bit, std::memory_order_seq_cst);
    poll_parked.fetch_or(bit, std::memory_order_seq_cst);
    const u64 initial = value(), end = now + poll_most;
    const u64 stores_before = poll_store_wakes.load(std::memory_order_relaxed);
    const u64 looping_from = host_clock.counter();
    u64 waits = 0, longest_wait = 0;
    bool changed = false;
    poll_site &site = poll_sites[n];
    for (;;) {
        if (park_events.load(std::memory_order_seq_cst) != seen) {
            site.by_event.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        if (value() != initial) {
            changed = true;
            (poll_store_wakes.load(std::memory_order_relaxed) != stores_before ? site.by_store : site.by_change).fetch_add(1, std::memory_order_relaxed);
            break;
        }
        const u64 at = host_clock.counter();
        if (at >= end) {
            ++poll_timeouts[th];
            site.by_limit.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        // Its own decrementer due: the interrupt is the thread's to take (inside this call it cannot, and
        // the sleep would end at once, again and again, until the limit).
        if (dec_local && dec_counter(threads[th]) <= at) {
            site.by_event.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        const u64 want = std::min(end, at + poll_check);
        const u64 asleep_from = host_clock.counter();
        free_wait(th, want);
        ++waits;
        longest_wait = std::max(longest_wait, host_clock.counter() - asleep_from);
        // A sleep far past its deadline (XBOX360_POLL_LATE=1 reports each, a few): what its timer was.
        if (const u64 woke = host_clock.counter(); woke > want + host_clock.counter_hz / 200) {
            static std::atomic<u32> told{0};
            static const bool tell = test_env("XBOX360_POLL_LATE") != nullptr;
            if (tell && told.fetch_add(1, std::memory_order_relaxed) < 12)
                std::fprintf(stderr, "[xbox360] poll park: thread %u slept %.1f ms past its deadline (asked %.0f us; timer_at %+.1f ms, "
                                     "dec %+.1f ms from the deadline; bell %u, frame %llu)\n",
                             th, static_cast<double>(woke - want) * 1e3 / host_clock.counter_hz,
                             static_cast<double>(want - at) * 1e6 / host_clock.counter_hz,
                             timer_at[th] ? (static_cast<double>(timer_at[th]) - static_cast<double>(want)) * 1e3 / host_clock.counter_hz : 0.0,
                             dec_local ? (static_cast<double>(dec_counter(threads[th])) - static_cast<double>(want)) * 1e3 / host_clock.counter_hz : 0.0,
                             free_bells[th].rung.load(std::memory_order_relaxed), static_cast<unsigned long long>(frames));
        }
    }
    poll_parked.fetch_and(~bit, std::memory_order_seq_cst);
    parked.fetch_and(~bit, std::memory_order_seq_cst);
    poll_watch[th].store(~0ull, std::memory_order_relaxed);
    const u64 to = host_clock.counter();
    if (to - now > host_clock.counter_hz / 200 && test_env("XBOX360_POLL_LATE")) {
        static std::atomic<u32> told{0};
        if (told.fetch_add(1, std::memory_order_relaxed) < 12)
            std::fprintf(stderr, "[xbox360] poll park: thread %u parked %.1f ms (%.1f ms before its loop; %llu waits, the longest %.1f ms; frame %llu)\n",
                         th, static_cast<double>(to - now) * 1e3 / host_clock.counter_hz,
                         static_cast<double>(looping_from - now) * 1e3 / host_clock.counter_hz, static_cast<unsigned long long>(waits),
                         static_cast<double>(longest_wait) * 1e3 / host_clock.counter_hz, static_cast<unsigned long long>(frames));
    }
    if (PPC::jit::cycle_tally) smt_mark(th, true, to);
    ++poll_parks[th];
    poll_park_ticks[th] += to - now;
    if (changed) ++poll_changed[th];
    site.parks.fetch_add(1, std::memory_order_relaxed);
    site.ticks.fetch_add(to - now, std::memory_order_relaxed);
    if (to - now > site.longest.load(std::memory_order_relaxed)) site.longest.store(to - now, std::memory_order_relaxed);
    // The sleep may have taken a ring meant for an interrupt or the thread's decrementer: the chain
    // leaves at its next block entry, and the thread's turn looks.
    ci.leave_soon();
    // From native code, a page that went while the thread slept (its TLB entry reloaded by another): declined as
    // before the park, the interpreter running the call again to take the exception (Mass Effect 2 at frame ~5,100,
    // 71f4f082e's check having passed before the park).
    if (PPC::native_host_call && translate(ea, access::read).what == translation::kind::fault) return false;
    PPC::decode(s.displaced)->exec(c, s.displaced); // the word as it is now, for the loop's compare
    cycles = slept(th, to - now);
    return true;
}
