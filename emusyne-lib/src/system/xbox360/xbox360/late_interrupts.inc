// XBOX360_LATE_IRQ=ms: a thread with an interrupt deliverable (pending above its priority) for that
// long, its state printed (read without its lock: a diagnostic), every 20 ms while it lasts, at most
// 400 lines.
void core::late_interrupts() {
    static const char *env = test_env("XBOX360_LATE_IRQ");
    if (!env) return;
    static const u64 after = host_clock.counter_hz * std::strtoull(env, nullptr, 10) / 1000;
    static std::array<u64, THREADS> since{}, said{};
    static u32 lines = 0;
    const u64 now = host_clock.counter();
    for (u32 t = 0; t < THREADS; ++t) {
        const u8 v = iic.deliverable(t);
        if (v == IIC::VECTOR_NONE) {
            if (since[t] && said[t])
                std::fprintf(stderr, "[xbox360 late interrupt] thread %u: taken after %.1f ms\n", t,
                             1000.0 * static_cast<double>(now - since[t]) / static_cast<double>(host_clock.counter_hz));
            since[t] = said[t] = 0;
            continue;
        }
        if (!since[t]) since[t] = now;
        if (now - since[t] < after || (said[t] && now - said[t] < host_clock.counter_hz / 50) || lines >= 400) continue;
        said[t] = now;
        ++lines;
        PPC::core &c = threads[t];
        std::fprintf(stderr,
                     "[xbox360 late interrupt] thread %u: vector %02x deliverable %.1f ms; priority %02llx pending %08x, EE %d, pc %08llx lr "
                     "%08llx, where %u, sleeping %d, parked %d, suspended %d, decrementer pending %d, controller version %u seen %u none %d; "
                     "rung %d, last rung %.2f ms ago (asleep %d), asleep since %.2f ms ago, %llu WFI exits\n",
                     t, v, 1000.0 * static_cast<double>(now - since[t]) / static_cast<double>(host_clock.counter_hz),
                     static_cast<unsigned long long>(IIC::priority(iic.blocks[t])), IIC::pending(iic.blocks[t]),
                     (c.regs.msr & PPC::MSR_EE) ? 1 : 0, static_cast<unsigned long long>(c.regs.pc & 0xffffffff),
                     static_cast<unsigned long long>(c.regs.lr & 0xffffffff), free_where[t].load(std::memory_order_relaxed),
                     free_bells[t].sleeping.load(std::memory_order_relaxed) ? 1 : 0, free_parked[t] ? 1 : 0,
                     std::atomic_ref<bool>(c.suspended).load(std::memory_order_relaxed) ? 1 : 0,
                     std::atomic_ref<bool>(c.dec_pending).load(std::memory_order_relaxed) ? 1 : 0,
                     iic.version[t].load(std::memory_order_relaxed), iic_seen[t], iic_none[t] ? 1 : 0,
                     free_bells[t].rung.load(std::memory_order_relaxed),
                     1000.0 * static_cast<double>(now - std::min(now, late_wake[t].load(std::memory_order_relaxed) >> 1)) /
                         static_cast<double>(host_clock.counter_hz),
                     static_cast<int>(late_wake[t].load(std::memory_order_relaxed) & 1),
                     1000.0 * static_cast<double>(now - std::min(now, late_slept[t].load(std::memory_order_relaxed))) /
                         static_cast<double>(host_clock.counter_hz),
                     static_cast<unsigned long long>(late_wfi[t].load(std::memory_order_relaxed)));
    }
}
