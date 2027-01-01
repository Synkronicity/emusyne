// A device's access in the chain (an instruction seen to take the slow path): the machine's own
// path, called. Where the translation faults, or the access stopped the machine, the chain leaves
// at the instruction (the extension cell: its address, and the instructions from it on, refunded),
// as the interpreter leaves its loop.
PPC_CI_CC void h_io_exit(CI_ARGS) {
    rs->budget += c[1].p.exit.refund;
    cpu->regs.pc = c[1].p.exit.next | key_of(cpu);
    rs->at = c;
    rs->exit = exit_kind::interp;
}
// A device's access from a chain, its code run with the host in round to nearest (a chain in another
// FPSCR[RN] runs the host in that mode: engine::enter), as it runs outside chains.
struct nearest_scope {
#if defined(__aarch64__)
    u64 saved{};
    nearest_scope() {
        asm volatile("mrs %0, fpcr" : "=r"(saved));
        if (saved & (3ull << 22)) asm volatile("msr fpcr, %0" ::"r"(saved & ~(3ull << 22)));
    }
    ~nearest_scope() {
        if (saved & (3ull << 22)) asm volatile("msr fpcr, %0" ::"r"(saved));
    }
#elif defined(__x86_64__)
    u32 saved{};
    nearest_scope() {
        asm volatile("stmxcsr %0" : "=m"(saved));
        if (saved & (3u << 13)) {
            const u32 nearest = saved & ~(3u << 13);
            asm volatile("ldmxcsr %0" ::"m"(nearest));
        }
    }
    ~nearest_scope() {
        if (saved & (3u << 13)) asm volatile("ldmxcsr %0" ::"m"(saved));
    }
#endif
};
// Free running, what one device access costs in the thread's tally of cycles emulated (not its time
// base, which keeps to the wall clock): realistic polls, so the tally says how near 3.2 GHz the
// thread's work runs (XBOX360_DEVICE_CYCLES; engine::run sets it). How many were charged.
u32 device_cycles = 320;
std::atomic<u64> device_charges{};
inline void charge_device(run_state *rs) {
    if (!jit::cycle_tally) return;
    const engine_thread_state &t = engine::thread_state();
    if (!t.self || !t.self->free_running) return;
    rs->count -= device_cycles;
    device_charges.fetch_add(1, std::memory_order_relaxed);
}
[[gnu::noinline]] bool io_read_nearest(run_state *rs, core &c, u64 at, u32 size, u64 &raw) {
    charge_device(rs);
    const nearest_scope nearest;
    return rs->m->io_read(rs->m->opaque, c, at, size, raw);
}
[[gnu::noinline]] bool io_write_nearest(run_state *rs, core &c, u64 at, u32 size, u64 value) {
    charge_device(rs);
    const nearest_scope nearest;
    return rs->m->io_write(rs->m->opaque, c, at, size, value);
}
template<u32 SIZE, bool SIGN, bool REV, form F, bool SF> PPC_CI_CC void h_io_load(CI_ARGS) {
    const u64 ea = effective<F>(cpu, c);
    u64 raw;
    if (!io_read_nearest(rs, *cpu, access_address<SF>(ea), SIZE, raw)) [[unlikely]] CI_TAIL h_io_exit(PPC_CI_ORDER(cpu, c, rs, ap));
    if (cpu->stopped) [[unlikely]] {
        // The machine refused the access: the instruction did not complete, as the interpreter has it.
        rs->budget += c[1].p.exit.refund;
        cpu->regs.pc = c[1].p.exit.next | key_of(cpu);
        rs->exit = exit_kind::interp;
        return;
    }
    // The machine's value is the bytes read as one big-endian number.
    const u64 v = REV ? swap<SIZE>(raw) : raw;
    gpr(cpu, c->p.r.rd) = SIGN ? extend<SIZE>(v) : v;
    if constexpr (F == F_DU || F == F_XU) gpr(cpu, c->p.r.ra) = ea;
    CI_NEXT2;
}
template<u32 SIZE, bool REV, form F, bool SF> PPC_CI_CC void h_io_store(CI_ARGS) {
    const u64 ea = effective<F>(cpu, c);
    const u64 v = gpr(cpu, c->p.r.rd);
    // As the interpreter hands it over: the whole register (the machine writes its low bytes).
    const u64 value = REV ? swap<SIZE>(v) : v;
    if (!io_write_nearest(rs, *cpu, access_address<SF>(ea), SIZE, value)) [[unlikely]] CI_TAIL h_io_exit(PPC_CI_ORDER(cpu, c, rs, ap));
    if (cpu->stopped) [[unlikely]] {
        rs->budget += c[1].p.exit.refund;
        cpu->regs.pc = c[1].p.exit.next | key_of(cpu);
        rs->exit = exit_kind::interp;
        return;
    }
    if constexpr (F == F_DU || F == F_XU) gpr(cpu, c->p.r.ra) = ea;
    CI_NEXT2;
}
