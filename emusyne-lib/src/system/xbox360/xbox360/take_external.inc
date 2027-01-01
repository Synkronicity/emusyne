// The interrupt controller's line to a thread: with MSR[EE] set and a vector above its priority
// pending, the External interrupt. In the reference mode this is asked at each slice's start and
// after each instruction that leaves EE set; the interrupt's handler acknowledges it at the IIC.
void core::take_external(PPC::core &c, bool slice_start) {
    if (!(c.regs.msr & PPC::MSR_EE)) return;
    if (iic.deliverable(c.regs.pir) == IIC::VECTOR_NONE) {
        // The Decrementer, below the External interrupt in priority (Book III 6.7). The 1888 kernel
        // ends each processor's system time slice with it (0x8005FC9C). Taken at slices' starts
        // only (DEC moves between rounds, so at most a slice late); after an instruction that sets
        // EE it waits for the next slice start.
        if (slice_start && std::atomic_ref<bool>(c.dec_pending).load(std::memory_order_acquire)) {
            report_unmodelled("xbox360 threads", "the decrementer interrupt: taken at the next slice's start after DEC passes zero (up to a slice late)");
            if (c.regs.pir < THREADS) irq_taken[c.regs.pir][32].fetch_add(1, std::memory_order_relaxed);
            c.take_decrementer_interrupt();
        }
        return;
    }
    if (mmu_trace)
        std::fprintf(stderr, "[xbox360 mmu] thread %u: external interrupt (vector %02x) at %016llx, MSR %016llx, r1 %016llx\n",
                     c.regs.pir, iic.deliverable(c.regs.pir), static_cast<unsigned long long>(c.regs.pc),
                     static_cast<unsigned long long>(c.regs.msr), static_cast<unsigned long long>(c.regs.gpr[1]));
    if (c.regs.pir < THREADS)
        if (const u8 v = iic.deliverable(c.regs.pir); v != IIC::VECTOR_NONE) irq_taken[c.regs.pir][(v >> 2) & 31].fetch_add(1, std::memory_order_relaxed);
    if (irq_latency && c.regs.pir < THREADS)
        if (const u64 raised = irq_raised[c.regs.pir].exchange(0, std::memory_order_relaxed)) {
            const double us = 1e6 * static_cast<double>(host_clock.counter() - std::min(host_clock.counter(), raised >> 1)) /
                              static_cast<double>(host_clock.counter_hz);
            static constexpr double edges[7] = {5, 10, 25, 50, 100, 250, 1000};
            u32 b = 0;
            while (b < 7 && us >= edges[b]) ++b;
            irq_hist[(raised & 1) * 8 + b].fetch_add(1, std::memory_order_relaxed);
        }
    c.take_external_interrupt();
}
