#pragma once
#include <chrono>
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
// Its ticks a second: arm64's cntfrq_el0; x86's invariant TSC measured once against the steady clock (20 ms).
static inline unsigned long long emu_rdtsc_hz() {
#if defined(__aarch64__)
    unsigned long long v; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v)); return v;
#elif defined(__x86_64__) || defined(__i386__)
    static const unsigned long long hz = [] {
        const auto t0 = std::chrono::steady_clock::now();
        const unsigned long long r0 = __builtin_ia32_rdtsc();
        std::chrono::steady_clock::time_point t1;
        do t1 = std::chrono::steady_clock::now(); while (t1 - t0 < std::chrono::milliseconds(20));
        const unsigned long long r1 = __builtin_ia32_rdtsc();
        const double seconds = std::chrono::duration<double>(t1 - t0).count();
        return static_cast<unsigned long long>(static_cast<double>(r1 - r0) / seconds);
    }();
    return hz;
#else
    return 1000000000ull;
#endif
}
// A spin-wait's hint to the processor: x86's pause, arm64's yield.
static inline void emu_cpu_relax() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ volatile("yield");
#endif
}
