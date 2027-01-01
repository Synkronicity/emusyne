// The cycles published first, then whether it is idle: the credit's publication clears the mark
// before it publishes the cycles, so this can miss a credit for an instant (the next look has it)
// but never counts one twice.
u64 core::rt_tally(u32 t, u64 now) {
    const u64 cycles = perf_cycles[t].load(std::memory_order_acquire);
    const u64 since = std::atomic_ref<u64>(tally_idle_since[t]).load(std::memory_order_acquire);
    if (!since || now <= since) return cycles;
    return cycles + mc_per_tick.floor(now - since);
}
