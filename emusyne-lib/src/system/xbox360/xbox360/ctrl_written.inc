// A CTRL write (CBE Handbook Table 10-3): a thread can suspend itself and resume its sibling, never
// suspend the sibling; RUN is kept with its history bit. Only in hypervisor state.
void core::ctrl_written(PPC::core &who, u32 value) {
    if ((who.regs.msr & (PPC::MSR_HV | PPC::MSR_PR)) != PPC::MSR_HV) {
        report_unmodelled("xbox360 CTRL", "a write outside hypervisor state, ignored as the hardware does");
        return;
    }
    PPC::core_shared &s = *who.shared;
    const u32 t = who.regs.pir, sibling = t ^ 1;
    const u32 own_te = who.second_thread ? PPC::CTRL_TE1 : PPC::CTRL_TE0;
    const u32 other_te = who.second_thread ? PPC::CTRL_TE0 : PPC::CTRL_TE1;
    if (value & PPC::CTRL_RUN) s.ctrl |= who.second_thread ? 0x4000u : 0x8000u;
    s.ctrl = (s.ctrl & ~PPC::CTRL_RUN) | (value & PPC::CTRL_RUN);
    if ((value & other_te) && !(s.ctrl & other_te)) {
        s.ctrl |= other_te;
        wake_thread(sibling, 0b101); // resumed by a CTRL write
    }
    if (!(value & own_te)) {
        s.ctrl &= ~own_te;
        std::atomic_ref<bool>(who.suspended).store(true, std::memory_order_release);
        cpu_power_settle();
    }
}

// A resumed thread starts at the system reset vector (CBE Handbook 10.8.2).
void core::wake_thread(u32 t, u32 reason) {
    PPC::core &c = threads[t];
    if (!c.suspended) return;
    c.shared->ctrl |= (t & 1) ? PPC::CTRL_TE1 : PPC::CTRL_TE0;
    ever_ran[t] = true;
    c.system_reset(reason);
    // Free running, its host thread sees the reset state once it sees the thread resumed.
    std::atomic_ref<bool>(c.suspended).store(false, std::memory_order_release);
    if (free_running.load(std::memory_order_acquire)) free_wake(t);
}
