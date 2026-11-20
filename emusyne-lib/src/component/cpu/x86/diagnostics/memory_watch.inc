template<variants V>
void core<V>::configure_staged_stack_watch(const staged_stack_watch_config &options) {
    staged_stack_watch_options = options;
    staged_stack_watch_records = 0;
}

template<variants V>
__attribute__((noinline)) void core<V>::note_staged_stack_write(const u32 *physical,
                                                              u64 value, u32 size) {
    const auto &watch = staged_stack_watch_options;
    if (!watch.physical_byte || staged_stack_watch_records >= watch.record_limit) return;
    const u64 cpu = cpu_clock();
    if (cpu < watch.cpu_cycle_from || cpu >= watch.cpu_cycle_to) return;
    FILE *out = watch.output ? watch.output : stderr;
    for (u32 n = 0; n < size && staged_stack_watch_records < watch.record_limit; ++n) {
        if (physical[n] != *watch.physical_byte) continue;
        fprintf(out,
                "[x86-staged-stack-watch] phys=%08x value=%02x operand=%016llx "
                "size=%u byte=%u eip=%08x start=%08x cpu=%llu master=%llu\n",
                physical[n], static_cast<u8>(value >> (n * 8)),
                static_cast<unsigned long long>(value), size, n, regs.EIP, d.start_IP,
                static_cast<unsigned long long>(cpu),
                static_cast<unsigned long long>(cached_chain_master_cycles
                    ? *cached_chain_master_cycles : 0));
        fflush(out);
        ++staged_stack_watch_records;
    }
}
