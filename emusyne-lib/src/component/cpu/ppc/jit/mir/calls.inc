// XBOX360_JIT_MIR_REFUSE=name,name...: those instructions left to the direct tier (bisecting).
// hostcall from MIR code: the machine's call (run_host_call), its cycles off the budget, the host
// at nearest around it (the chain may run in the guest's FPSCR[RN] mode), as the direct tier's.
// 1 where it ran (the PC is where it goes on), 0 where the machine has none.
// Native code's calls into C (the report's): host calls, and VMX ops the interpreter's handler does.
std::atomic<u64> mir_host_calls{0}, mir_interpreter_calls{0};
u64 host_call_from_mir(core *c, u64 op, u64 cia, i64 *budget) {
    mir_host_calls.fetch_add(1, std::memory_order_relaxed);
    u64 fpcr = 0;
#if defined(__aarch64__)
    asm volatile("mrs %0, fpcr" : "=r"(fpcr));
    if (fpcr & (3ull << 22)) asm volatile("msr fpcr, %0" ::"r"(fpcr & ~(3ull << 22)));
#elif defined(__x86_64__)
    u32 mxcsr;
    asm volatile("stmxcsr %0" : "=m"(mxcsr));
    if (mxcsr & (3u << 13)) {
        const u32 nearest = mxcsr & ~(3u << 13);
        asm volatile("ldmxcsr %0" ::"m"(nearest));
    }
#endif
    u64 cycles = 0;
    native_host_call = true;
    const bool ran = run_host_call(*c, static_cast<u32>(op), cia, cycles);
    native_host_call = false;
    if (ran) *budget -= static_cast<i64>(cycles);
#if defined(__aarch64__)
    if (fpcr & (3ull << 22)) asm volatile("msr fpcr, %0" ::"r"(fpcr));
#elif defined(__x86_64__)
    if (mxcsr & (3u << 13)) asm volatile("ldmxcsr %0" ::"m"(mxcsr));
#endif
    return ran ? 1 : 0;
}

// A pure VMX op's interpreter handler from MIR code, the host at nearest around it (VMX rounds so,
// and the chain may run in FPSCR[RN]'s mode), as the direct tier's call_interpreter.
u64 interpret_from_mir(core *c, u64 op, u64 exec) {
    mir_interpreter_calls.fetch_add(1, std::memory_order_relaxed);
    u64 fpcr = 0;
#if defined(__aarch64__)
    asm volatile("mrs %0, fpcr" : "=r"(fpcr));
    if (fpcr & (3ull << 22)) asm volatile("msr fpcr, %0" ::"r"(fpcr & ~(3ull << 22)));
#elif defined(__x86_64__)
    u32 mxcsr;
    asm volatile("stmxcsr %0" : "=m"(mxcsr));
    if (mxcsr & (3u << 13)) {
        const u32 nearest = mxcsr & ~(3u << 13);
        asm volatile("ldmxcsr %0" ::"m"(nearest));
    }
#endif
    reinterpret_cast<void (*)(core &, u32)>(exec)(*c, static_cast<u32>(op));
#if defined(__aarch64__)
    if (fpcr & (3ull << 22)) asm volatile("msr fpcr, %0" ::"r"(fpcr));
#elif defined(__x86_64__)
    if (mxcsr & (3u << 13)) asm volatile("ldmxcsr %0" ::"m"(mxcsr));
#endif
    return 0;
}

bool refused_by_name(std::string_view name) {
    static const std::string list = [] {
        const char *v = test_env("XBOX360_JIT_MIR_REFUSE");
        return v ? "," + std::string(v) + "," : std::string();
    }();
    return !list.empty() && list.find("," + std::string(name) + ",") != std::string::npos;
}
