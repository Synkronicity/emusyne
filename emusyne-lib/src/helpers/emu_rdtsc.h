#pragma once
// arm64 uses the virtual counter, cntvct_el0
static inline unsigned long long emu_rdtsc() {
#if defined(__x86_64__) || defined(__i386__)
    return __builtin_ia32_rdtsc();
#elif defined(__aarch64__)
    unsigned long long v; __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v)); return v;
#else
    return 0;
#endif
}
// Its ticks a second, where the processor says (arm64's cntfrq_el0; elsewhere 1e9, for a reader that only reports).
static inline unsigned long long emu_rdtsc_hz() {
#if defined(__aarch64__)
    unsigned long long v; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v)); return v;
#else
    return 1000000000ull;
#endif
}
