u64 core::dec_counter(PPC::core &c) {
    if (c.dec_deadline == ~0ull) return ~0ull;
    const u64 now = host_clock.counter(), tb = c.read_tb();
    if (c.dec_deadline <= tb) return now;
    // A time base tick is 64 machine cycles at 3.2 GHz.
    const u64 ticks = c.dec_deadline - tb;
    if (ticks >> 57) return now + static_cast<u64>(static_cast<unsigned __int128>(ticks) * 64 * host_clock.counter_hz / 3'200'000'000ull);
    return now + tick_per_mc.floor(ticks * 64);
}

// The calling thread's own vCPU timer, for its decrementer (free running at EL1): its handler
// arms the event pages, so native code leaves at its next block entry and the chunk loop takes it.
void core::arm_dec(PPC::core &c, bool fired) {
    if (core_mode) {
        core_arm(worker_of(c.regs.pir), fired);
        return;
    }
    // Thread 0's one timer is for its decrementer or the timeline's next event, whichever comes
    // first: a decrementer written mid-chunk (mtdec, often its longest count, 43 s) must not put
    // the timeline's off, or thread 0's chunk, which only a timer or a kick ends, runs on that long.
    if (c.regs.pir == 0 && !device_timeline) {
        if (const u64 at = std::min(dec_counter(c), timeline_due ? timeline_due : ~u64{0}); at != ~0ull && (at != timer_at[0] || fired)) {
            host_clock.arm(at);
            timer_at[0] = at;
            dec_armed[0] = ~0ull;
        }
        return;
    }
    u64 &armed = dec_armed[c.regs.pir];
    if (c.dec_deadline == armed && !fired) return;
    armed = c.dec_deadline;
    timer_at[c.regs.pir] = 0;
    if (const u64 at = dec_counter(c); at != ~0ull) {
        host_clock.arm(at);
        timer_at[c.regs.pir] = at;
    }
}

u64 core::live_time_base(PPC::core &c) {
    const u64 timeline = std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire);
    const u64 tb = std::atomic_ref<u64>(c.shared->tb).load(std::memory_order_acquire);
    // The machine cycles now: at native mftb's rate where it computes the time base itself
    // (jit::live_tb), so the two never disagree; else rt_machine_at's.
    const u64 counter = host_clock.counter();
    u64 now = rt_machine_at(counter);
    if (const u64 rate = PPC::jit::live_tb.mc_per_tick_q32; rate && PPC::jit::live_tb.anchor) {
        now = rt_anchor_machine;
        if (counter > rt_anchor_counter) now += static_cast<u64>((static_cast<unsigned __int128>(counter - rt_anchor_counter) * rate) >> 32);
    }
    u64 live = tb + (now > timeline ? (now >> 6) - (timeline >> 6) : 0);
    // The timeline's step between the two loads can make it read ahead or behind by that step:
    // never below what this thread read before.
    if (live < c.tb_seen) live = c.tb_seen;
    c.tb_seen = live;
    return live;
}
