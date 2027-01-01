// A thread spinning in the idle loop with nothing to wake it: interrupts on, the byte clear, no
// external interrupt deliverable to it and no decrementer pending. It is set at the loop's top with
// the loop's own state (r3 0, CR0 equal), which the loop would leave as it is, and runs no slice
// until something changes. The loop would see another thread's store at its next slice start, as
// the check does.
bool core::idle_parked(PPC::core &c) {
    const u64 top = idle_parking && !(c.regs.pc & 3) ? idle_top_of(c.regs.pc) : 0;
    if (!top) return false;
    if (!(c.regs.msr & PPC::MSR_EE) || std::atomic_ref<bool>(c.dec_pending).load(std::memory_order_acquire) ||
        iic.deliverable(c.regs.pir) != IIC::VECTOR_NONE)
        return false;
    if (!ram) return false;
    for (u32 i = 0; i < IDLE_WORDS.size(); ++i) {
        const u8 *w = ram + (top - 0x80000000u) + 4 * i;
        if ((u32{w[0]} << 24 | u32{w[1]} << 16 | u32{w[2]} << 8 | w[3]) != IDLE_WORDS[i]) return false;
    }
    // Translated as thread c's (free running, its host thread already names it: tls_cpu).
    PPC::core *was = running;
    if (!tls_cpu) running = &c;
    // The byte's address as the load forms it: 32 bits wide outside 64-bit mode.
    const u64 ea = c.regs.gpr[13] + 8;
    const translation t = translate(c.mode64() ? ea : ea & 0xffffffffu, access::read);
    running = was;
    if (t.what != translation::kind::ram || t.physical >= RAM_SIZE || ram[t.physical]) return false;
    c.regs.pc = top;
    c.regs.gpr[3] = 0;
    c.regs.crf[0] = static_cast<u8>(2 | (c.regs.xer >> 31)); // EQ, and SO from XER
    return true;
}

// The machine time of the next thing that can change a parked thread's lot: the next millisecond
// (the devices, the display, the SMC's clock), the next poll of a held command ring, the earliest
// decrementer to pass zero, and the debug switches' points.
u64 core::next_event() const {
    u64 next = (machine_cycles / CLOCK_PERIOD + 1) * CLOCK_PERIOD;
    // Free running with a device thread, it polls a held ring on its own timer (device_turn).
    if (xenos_gpu.cp.held() && !(device_thread && free_running.load(std::memory_order_acquire)))
        next = std::min(next, (machine_cycles / GPU::core::WAIT_POLL + 1) * GPU::core::WAIT_POLL);
    if (const u64 due = xenos_gpu.display_due.load(std::memory_order_relaxed); due > machine_cycles) next = std::min(next, due);
    if (!dec_local)
        for (const auto &c : threads)
            if (!c.suspended) next = std::min(next, ((machine_cycles >> 6) + c.regs.dec + 1) << 6);
    for (u64 at : {stop_at, hits_from, state_period ? state_next : 0, trace_at, slice_log_from, slice_log_to})
        if (at > machine_cycles) next = std::min(next, at);
    for (const sata_delay &d : sata_delays)
        if (d.due > machine_cycles && !d.released) next = std::min(next, d.due);
    for (const sata_line &l : sata_lines)
        if (l.due > machine_cycles) next = std::min(next, l.due);
    return next;
}
