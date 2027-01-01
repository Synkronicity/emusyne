// A thread's decrementer, in microseconds of machine time from the time base the machine has given it (-1: none). Read as a
// diagnostic does, nothing moved: dec_counter reads the thread's live time base, which never goes back (tb_seen), and the stall
// watcher reading it through a pause had every thread's time 18 s ahead at play (the clock's anchor the old one till then).
long long core::dec_us(const PPC::core &c) const {
    const u64 deadline = __atomic_load_n(&c.dec_deadline, __ATOMIC_RELAXED);
    if (deadline == ~0ull) return -1;
    const u64 tb = __atomic_load_n(&c.shared->tb, __ATOMIC_RELAXED);
    return deadline > tb ? static_cast<long long>((deadline - tb) * 64 / 3200) : 0; // a tick: 64 machine cycles at 3.2 GHz
}

// Where each thread is and what it was asked, and the deadlines that end turns and sleeps (the stall reports': rt_hitch's and
// XBOX360_STALL_WATCH's), read without locks: a diagnostic.
void core::stall_report(u64 now) {
    // Where each thread is and what it was asked, as this thread sees it (native code keeps most in registers; the block's
    // address only with XBOX360_GUEST_PROFILE).
    for (u32 t = 0; t < THREADS; ++t) {
        const PPC::core &c = threads[t];
        std::fprintf(stderr, "[xbox360 hitch]   t%u at %u, pc %010llx lr %010llx msr %016llx block %08x, ran %llu; asked %d hint %u rung %u asleep %u, "
                             "pending %08x priority %02x, spin %u, slice end %lld us\n",
                     t, free_where[t].load(std::memory_order_relaxed), static_cast<unsigned long long>(c.regs.pc), static_cast<unsigned long long>(c.regs.lr),
                     static_cast<unsigned long long>(c.regs.msr), c.profile_pc, static_cast<unsigned long long>(c.cycles), PPC::jit::leave_waits(const_cast<PPC::core &>(c)) ? 1 : 0,
                     c.irq_hint, free_bells[t].rung.load(std::memory_order_relaxed), free_bells[t].sleeping.load(std::memory_order_relaxed),
                     IIC::pending(iic.blocks[t]), static_cast<u32>(IIC::priority(iic.blocks[t]) & 0xff), c.spin_yield,
                     core_slice_end[t / 2] ? static_cast<long long>((static_cast<i64>(core_slice_end[t / 2]) - static_cast<i64>(now)) * 1'000'000 / static_cast<i64>(host_clock.counter_hz)) : -1);
        // In the idle loop: the byte it polls (its processor block's +8), which another processor's store hands it work by,
        // and whether this thread is parked on it.
        if (idle_top_of(c.regs.pc) && ram) {
            const u64 ea = c.regs.gpr[13] + 8;
            const translation tr = translate(c.mode64() ? ea : ea & 0xffffffffu, access::read);
            if (tr.what == translation::kind::ram && tr.physical < RAM_SIZE)
                std::fprintf(stderr, "[xbox360 hitch]     t%u's idle byte (r13 %llx + 8, physical %llx) = %02x, parked %d\n", t,
                             static_cast<unsigned long long>(c.regs.gpr[13]), static_cast<unsigned long long>(tr.physical), ram[tr.physical],
                             free_parked[t] ? 1 : 0);
        }
    }
    // Each SATA port's drive: its status, a read the host has not finished (late), a transfer staged and how far it moved, its
    // interrupt line, the bus master's command and status, the transfer's hold (sata_delays); the disc reader's reads asked
    // and over. (Whether a stall is a read stuck in the machine or an interrupt the guest never acted on.)
    for (u32 n = 0; n < 2; ++n) {
        SATA::port &p = n ? sata_hdd : sata_dvd;
        const ATA::core &d = p.drive;
        u32 asked = 0, done = 0;
        if (!n) disc_reads.counts(asked, done);
        std::fprintf(stderr, "[xbox360 hitch]   %s: status %02x late %u, dma pending %d at %zu of %zu, irq %d taken %d seen %d; bus master command %02x "
                             "status %02x; hold due %lld us released %d; interrupt due %lld us; reader asked %u done %u\n",
                     p.name, d.status, static_cast<u32>(d.late), d.dma_pending, d.dma_position, d.dma_data.size(), d.irq, d.irq_taken, p.irq_seen,
                     p.dma.command, p.dma.status,
                     sata_delays[n].due ? static_cast<long long>((static_cast<i64>(sata_delays[n].due) - static_cast<i64>(machine_cycles)) / 3200) : -1,
                     sata_delays[n].released,
                     sata_lines[n].due ? static_cast<long long>((static_cast<i64>(sata_lines[n].due) - static_cast<i64>(machine_cycles)) / 3200) : -1,
                     asked, done);
    }
    // The waits that end a turn or a sleep, as microseconds from now (-1: none): each core's timer and slice end, each
    // thread's decrementer and park; the timeline against the frame's end; the device and GPU threads' places.
    const auto us = [&](u64 at) -> long long {
        return at && at != ~0ull ? static_cast<long long>((static_cast<i64>(at) - static_cast<i64>(now)) * 1'000'000 / static_cast<i64>(host_clock.counter_hz)) : -1;
    };
    const u64 mc = std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire), fe = free_end.load(std::memory_order_acquire);
    std::fprintf(stderr, "[xbox360 hitch]   timeline %llu, frame end %lld us of machine time away, real time %lld us ahead; device at %u, GPU at %u; "
                         "kicks %llu, taken in place %llu, steps %llu\n",
                 static_cast<unsigned long long>(mc), static_cast<long long>((static_cast<i64>(fe) - static_cast<i64>(mc)) / 3200),
                 static_cast<long long>((static_cast<i64>(rt_machine_at(now)) - static_cast<i64>(mc)) / 3200), free_where[DEVICE].load(std::memory_order_relaxed),
                 free_where[GPUT].load(std::memory_order_relaxed), static_cast<unsigned long long>(free_kicks.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(asked_taken.load(std::memory_order_relaxed)), static_cast<unsigned long long>(free_steps.load(std::memory_order_relaxed)));
    for (u32 w = 0; w < CORES; ++w)
        std::fprintf(stderr, "[xbox360 hitch]   core %u: timer %lld us, slice end %lld us; t%u decrementer %lld us park %lld us runnable %d; t%u decrementer %lld us park %lld us runnable %d\n",
                     w, us(core_timer_at[w]), us(core_slice_end[w]), 2 * w, dec_us(threads[2 * w]), us(park_until[2 * w]), core_runnable[2 * w] ? 1 : 0,
                     2 * w + 1, dec_us(threads[2 * w + 1]), us(park_until[2 * w + 1]), core_runnable[2 * w + 1] ? 1 : 0);
}

void core::stall_start() {
    host_call(+[](void *self) {
        auto &m = *static_cast<core *>(self);
        m.stall_running.store(true, std::memory_order_release);
        m.stall_thread = std::thread([&m] {
            u64 seen = ~0ull, since = m.host_clock.counter(), said = 0;
            while (m.stall_running.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                const u64 now = m.host_clock.counter(), f = std::atomic_ref<u64>(m.frames).load(std::memory_order_relaxed);
                if (f != seen) {
                    seen = f, since = now, said = 0;
                    continue;
                }
                const u64 ms = (now - since) * 1000 / m.host_clock.counter_hz;
                if (ms < m.stall_watch_ms || (said && now - said < 5 * m.host_clock.counter_hz)) continue;
                said = now;
                char stamp[16];
                wall_stamp(stamp);
                std::fprintf(stderr, "[xbox360 stall] %s frame %llu has not ended for %llu ms\n", stamp, static_cast<unsigned long long>(f),
                             static_cast<unsigned long long>(ms));
                m.stall_report(now);
            }
        });
        return 0;
    }, this);
}

void core::stall_stop() {
    if (!stall_thread.joinable()) return;
    host_call(+[](void *self) {
        auto &m = *static_cast<core *>(self);
        m.stall_running.store(false, std::memory_order_release);
        m.stall_thread.join();
        return 0;
    }, this);
}
