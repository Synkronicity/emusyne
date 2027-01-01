namespace {
// The pinned registers (the CI's handler arguments under preserve-none, and the budget), by host:
// AArch64 x20-x23 and x15; x86-64 r12-r15 (clang's preserve-none order, the window first: ci::CPU_BIAS) and rbx (callee-saved in
// Win64, so a call into C keeps it as it keeps the others).
#if defined(__x86_64__)
constexpr bool X86_HOST = true;
constexpr const char *PIN_WIN = "r12", *PIN_CPU = "r13", *PIN_RS = "r14", *PIN_AP = "r15", *PIN_BUD = "rbx";
constexpr i64 CPU_PAST = ci::CPU_BIAS; // (how far past the core its register points)
// The prologue's two instructions: mov rbx, [r14 + rs_budget] (7 bytes); mov qword [r14 + guard], 0 (11).
constexpr u32 PROLOGUE_BUDGET_BYTES = 7, PROLOGUE_GUARD_BYTES = 11, PROLOGUE_WORD_BYTES = 8;
#else
constexpr bool X86_HOST = false;
constexpr const char *PIN_CPU = "r20", *PIN_WIN = "r21", *PIN_RS = "r22", *PIN_AP = "r23", *PIN_BUD = "r15";
constexpr i64 CPU_PAST = 0;
constexpr u32 PROLOGUE_BUDGET_BYTES = 4, PROLOGUE_GUARD_BYTES = 4, PROLOGUE_WORD_BYTES = 0;
#endif
} // namespace

#if defined(__x86_64__)
bool host_has_fma() {
    static const bool fma = __builtin_cpu_supports("fma");
    return fma;
}
#else
constexpr bool host_has_fma() { return true; }
#endif

// FPCTL's rounding mode field: AArch64 FPCR.RMode (bits 22-23), x86-64 MXCSR.RC (bits 13-14); 3 rounds toward
// zero in both.
constexpr u64 HOST_RMODE = X86_HOST ? 3ull << 13 : 3ull << 22;

// x86-64 lowers the VMX emitter's NEON words to AVX (MIR's x86 backend): AVX2 (the variable shifts), FMA3 (fmla)
// and F16C (fcvtn) as well; without them, VMX stays the interpreter's there.
#if defined(__x86_64__)
bool host_vmx_lowering() {
    // XBOX360_JIT_X86_VMX=0 (a test switch): VMX the interpreter's.
    static const bool ok = __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma") && __builtin_cpu_supports("f16c") &&
                           !(test_env("XBOX360_JIT_X86_VMX") && *test_env("XBOX360_JIT_X86_VMX") == '0');
    return ok;
}
#else
constexpr bool host_vmx_lowering() { return true; }
#endif

u32 mir_prologue_budget_bytes() { return PROLOGUE_BUDGET_BYTES; }
u32 mir_prologue_guard_offset(bool free_layout) { return !free_layout ? PROLOGUE_BUDGET_BYTES : word_kicks ? PROLOGUE_WORD_BYTES : 0; }
u32 mir_prologue_guard_bytes(bool) { return PROLOGUE_GUARD_BYTES; } // (free running on x86-64: each block's own, native_block::guard_bytes)

int mir_tier_mode() {
    static const int mode = [] {
        const char *v = test_env("XBOX360_JIT_MIR");
#if defined(__aarch64__)
        if (!v || !*v) return 0;
#else
        // The direct tier writes AArch64 code alone: elsewhere MIR's, and before it a tier of the host's own (compile_trace),
        // are all there is. (Off unless asked for until 2026-12-22: a start without the switch ran the CI and nothing else.)
        if (!v || !*v) return 2;
#endif
        if (*v == '0') return 0;
        return std::string_view(v) == "only" || std::string_view(v) == "both" ? 2 : 1;
    }();
    return mode;
}
