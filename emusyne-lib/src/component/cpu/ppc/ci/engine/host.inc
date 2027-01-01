// Each host thread's run state, page-aligned, with the JIT's four guard pages after it
// (X360_PPC_JIT_DESIGN.md section 3): native code's one guard store is `str xzr, [x22, #4096 * k]`.
thread_local bool guards_attached{};

// FP's fast path not allowed for this core: MSR[FP] clear, or FPSCR[NI], a mode native FP code does
// not follow. FPSCR[RN] it follows: a chain entered with it other than nearest runs the host's FPCR
// in that mode (engine::enter; XBOX360_JIT_RN_OFF=1: such a chain's FP blocks leave, as before).
// VMX's: MSR[VEC] clear, or VSCR[NJ] clear (below).
bool rn_off() {
    static const bool off = test_env("XBOX360_JIT_RN_OFF") != nullptr;
    return off;
}
bool fp_off(const core &c) { return !(c.regs.msr & MSR_FP) || (c.regs.fpscr & (rn_off() ? 7 : 4)); }

// The host's counter (AArch64; elsewhere no JIT runs) and its frequency.
inline u64 host_ticks() {
#if defined(__aarch64__)
    u64 v;
    asm volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#elif defined(__x86_64__)
    return __builtin_ia32_rdtsc();
#else
    return 0;
#endif
}
inline u64 host_tick_hz() {
#if defined(__aarch64__)
    u64 v;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
#else
    return 1;
#endif
}

// The host's FP control (AArch64's FPCR, x86-64's MXCSR), read and written.
inline u64 host_fpcr() {
#if defined(__aarch64__)
    u64 v;
    asm volatile("mrs %0, fpcr" : "=r"(v));
    return v;
#elif defined(__x86_64__)
    u32 v;
    asm volatile("stmxcsr %0" : "=m"(v));
    return v;
#else
    return 0;
#endif
}
inline void set_host_fpcr(u64 v) {
#if defined(__aarch64__)
    asm volatile("msr fpcr, %0" ::"r"(v));
#elif defined(__x86_64__)
    const u32 w = static_cast<u32>(v);
    asm volatile("ldmxcsr %0" ::"m"(w));
#else
    (void)v;
#endif
}
// FPSCR[RN] (nearest, zero, +inf, -inf) as FPCR.RMode (bits 22-23: RN, RP, RM, RZ).
constexpr u64 RMODE_OF_RN[4] = {0, 3, 1, 2};
// The host's FP control with FPSCR[RN]'s rounding: FPCR.RMode, or MXCSR.RC (bits 13-14: nearest,
// down, up, toward zero).
inline u64 with_guest_rounding(u64 control, u32 rn) {
#if defined(__x86_64__)
    static constexpr u64 RC_OF_RN[4] = {0, 3, 2, 1};
    return (control & ~(3ull << 13)) | RC_OF_RN[rn] << 13;
#else
    return (control & ~(3ull << 22)) | RMODE_OF_RN[rn] << 22;
#endif
}
// VSCR[NJ] clear: native vector floating point always flushes denormals, as non-Java mode does.
bool vec_off(const core &c) { return !(c.regs.msr & MSR_VEC) || !(c.regs.vscr & (1u << 16)); }
