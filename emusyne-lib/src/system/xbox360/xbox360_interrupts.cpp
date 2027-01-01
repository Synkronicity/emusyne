// Interrupts as a thread takes them, and the threads' CTRL.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "component/cpu/ppc/host_mmu/ppc_host_mmu.h"
#include "component/cpu/ppc/jit/ppc_jit.h"
#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "gpu/xenos_tiling.h"
#include "xbox360_bus.h"
#include "xbox360_internal.h"
#include "xbox360_patches.h"

namespace XBOX360 {
// The interrupt controller's line to a thread: with MSR[EE] set and a vector above its priority
// pending, the External interrupt. In the reference mode this is asked at each slice's start and
// after each instruction that leaves EE set; the interrupt's handler acknowledges it at the IIC.
void core::take_external(PPC::core &c, bool slice_start) {
    if (!(c.regs.msr & PPC::MSR_EE)) return;
    if (iic.deliverable(c.regs.pir) == IIC::VECTOR_NONE) {
        // The Decrementer, below the External interrupt in priority (Book III 6.7). The 1888 kernel
        // ends each processor's system time slice with it (0x8005FC9C). Taken at slices' starts
        // only (DEC moves between rounds, so at most a slice late); after an instruction that sets
        // EE it waits for the next slice start.
        if (slice_start && std::atomic_ref<bool>(c.dec_pending).load(std::memory_order_acquire)) {
            report_unmodelled("xbox360 threads", "the decrementer interrupt: taken at the next slice's start after DEC passes zero (up to a slice late)");
            if (c.regs.pir < THREADS) irq_taken[c.regs.pir][32].fetch_add(1, std::memory_order_relaxed);
            c.take_decrementer_interrupt();
        }
        return;
    }
    if (mmu_trace)
        std::fprintf(stderr, "[xbox360 mmu] thread %u: external interrupt (vector %02x) at %016llx, MSR %016llx, r1 %016llx\n",
                     c.regs.pir, iic.deliverable(c.regs.pir), static_cast<unsigned long long>(c.regs.pc),
                     static_cast<unsigned long long>(c.regs.msr), static_cast<unsigned long long>(c.regs.gpr[1]));
    if (c.regs.pir < THREADS)
        if (const u8 v = iic.deliverable(c.regs.pir); v != IIC::VECTOR_NONE) irq_taken[c.regs.pir][(v >> 2) & 31].fetch_add(1, std::memory_order_relaxed);
    if (irq_latency && c.regs.pir < THREADS)
        if (const u64 raised = irq_raised[c.regs.pir].exchange(0, std::memory_order_relaxed)) {
            const double us = 1e6 * static_cast<double>(host_clock.counter() - std::min(host_clock.counter(), raised >> 1)) /
                              static_cast<double>(host_clock.counter_hz);
            static constexpr double edges[7] = {5, 10, 25, 50, 100, 250, 1000};
            u32 b = 0;
            while (b < 7 && us >= edges[b]) ++b;
            irq_hist[(raised & 1) * 8 + b].fetch_add(1, std::memory_order_relaxed);
        }
    c.take_external_interrupt();
}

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
} // namespace XBOX360
