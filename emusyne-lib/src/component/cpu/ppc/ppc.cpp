#include <atomic>
#include <bit>
#include <cstdarg>
#include <cstdio>
#include <unordered_set>
#include <mutex>
#include <cstdlib>

#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "ppc.h"

namespace PPC {

void core::reset() {
    regs = {};
    if (shared == &own_shared) own_shared.reset();
    suspended = false;
    tlb_last[0] = tlb_last[1] = ~0u;
    slb_last[0] = slb_last[1] = 0;
    // Boot code runs 64-bit and in hypervisor state.
    regs.msr = MSR_SF | MSR_HV;
    cycles = 0;
    cia = 0;
    dec_pending = false;
    stopped = false;
    stop_reason[0] = 0;
}

void core_shared::tick() {
    ++tb;
    if (hdec-- == 0) report_unmodelled("ppc", "the hypervisor decrementer passed zero: no exception is raised");
}

void core_shared::tick(u64 n) {
    if (!n) return;
    // One store others may read at once: with the threads on host threads of their own, mftb runs
    // while the timeline ticks.
    std::atomic_ref<u64>(tb).fetch_add(n, std::memory_order_relaxed);
    if (hdec < n) report_unmodelled("ppc", "the hypervisor decrementer passed zero: no exception is raised");
    hdec -= static_cast<u32>(n);
}

bool core::tick(u64 n) {
    if (!n) return false;
    // An atomic count down: with the threads on host threads of their own, the thread's mtdec may
    // run while the timeline ticks (a write racing a tick is off by at most that tick).
    const u32 was = std::atomic_ref<u32>(regs.dec).fetch_sub(static_cast<u32>(n), std::memory_order_relaxed);
    if (was >= n) return false;
    std::atomic_ref<bool>(dec_pending).store(true, std::memory_order_release);
    hint_interrupt();
    return true;
}

void core::tick() {
    // A Decrementer exception when DEC's bit 0 changes from 0 to 1 (Book III 7.3.4), pending until the
    // interrupt is taken (the machine takes it: take_decrementer_interrupt).
    if (regs.dec-- == 0) {
        dec_pending = true;
        hint_interrupt();
    }
}

void core::system_reset(u32 reason) {
    regs.srr0 = regs.pc;
    regs.srr1 = (regs.msr & ~(7ull << 19)) | (static_cast<u64>(reason & 7) << 19);
    // Book III's system reset: 64-bit, hypervisor state, relocation and interrupts off.
    regs.msr = MSR_SF | MSR_HV;
    regs.pc = 0x100;
    tlb_last[0] = tlb_last[1] = ~0u;
}

void core::interrupt(u32 vector, u64 srr0, u64 cause) { deliver(vector, srr0, cause, !(shared->lpcr & LPCR_LPES1)); }

void core::take_external_interrupt() { deliver(0x500, regs.pc, 0, !(shared->lpcr & LPCR_LPES0)); }

void core::take_decrementer_interrupt() {
    std::atomic_ref<bool>(dec_pending).store(false, std::memory_order_relaxed);
    deliver(0x900, regs.pc, 0, !(shared->lpcr & LPCR_LPES1));
}

void core::deliver(u32 vector, u64 srr0, u64 cause, bool to_hypervisor) {
    if (tell_interrupts) std::fprintf(stderr, "[ppc interrupt] t%u: vector %llx at %llx, dar %llx\n", static_cast<unsigned>(regs.pir), static_cast<unsigned long long>(vector), static_cast<unsigned long long>(srr0), static_cast<unsigned long long>(regs.dar));
    // XBOX360_EXC_LOG=1 (a debugging aid): each program or alignment exception (0x700, 0x600) taken,
    // the first 200: traps, illegal instructions, a guest's crash.
    static long exc_left = test_env("XBOX360_EXC_LOG") ? 200 : 0;
    if (exc_left > 0 && (vector == 0x700 || vector == 0x600)) {
        --exc_left;
        std::fprintf(stderr, "[ppc exception] %03x at %016llx (thread %llu), cause %016llx, lr %016llx, msr %016llx\n", vector,
                     static_cast<unsigned long long>(srr0), static_cast<unsigned long long>(regs.pir), static_cast<unsigned long long>(cause),
                     static_cast<unsigned long long>(regs.lr), static_cast<unsigned long long>(regs.msr));
    }
    // And each data or instruction storage or segment exception (0x300, 0x380, 0x400, 0x480) by its instruction's address,
    // each once, the first 400: a guest's wild access among the kernel's ordinary faults (a title that quits by itself).
    if (exc_left > 0 && vector >= 0x300 && vector <= 0x480) {
        static std::mutex lock;
        static std::unordered_set<u64> seen;
        const std::lock_guard held(lock);
        if (seen.size() < 400 && seen.insert(srr0 ^ u64{vector} << 48).second)
            std::fprintf(stderr, "[ppc exception] %03x at %016llx (thread %llu), DAR %016llx, DSISR %08llx, lr %016llx, msr %016llx\n", vector,
                         static_cast<unsigned long long>(srr0), static_cast<unsigned long long>(regs.pir), static_cast<unsigned long long>(regs.dar),
                         static_cast<unsigned long long>(regs.dsisr), static_cast<unsigned long long>(regs.lr), static_cast<unsigned long long>(regs.msr));
    }
    // SRR1 0:32, 37:41 and 48:63 from the MSR; 33:36 and 42:47 the cause.
    constexpr u64 FROM_MSR = 0xffffffff80000000ull | 0x07c00000ull | 0xffffull;
    regs.srr0 = srr0;
    regs.srr1 = (regs.msr & FROM_MSR) | (cause & ~FROM_MSR);
    u64 m = regs.msr & ~(MSR_IR | MSR_DR | MSR_EE | MSR_RI | MSR_PR | MSR_FP | MSR_VEC | MSR_FE0 | MSR_FE1 | MSR_BE | MSR_SE | MSR_PMM);
    m |= MSR_SF;
    if (to_hypervisor) m |= MSR_HV;
    if (m & MSR_HV) m &= ~MSR_LE;
    regs.msr = m;
    regs.pc = vector;
    ++interrupts_taken;
}

void core::raise(u32 vector, u64 srr0, u64 cause) {
    interrupt(vector, srr0, cause);
    throw interrupt_taken{};
}

void core::stop(const char *fmt, ...) {
    if (stopped) return; // the first reason is the one that matters
    stopped = true;
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(stop_reason, sizeof stop_reason, fmt, args);
    va_end(args);
}

u64 core::run(u64 budget) {
    u64 done = 0;
    while (done < budget && !stopped && !suspended) {
        cia = regs.pc;
        u32 op;
        try {
            op = mem.fetch(mem.ctx, cia);
        } catch (const interrupt_taken &) {
            ++done;
            ++cycles;
            continue;
        }
        if (stopped) break;
        const op_entry *e = decode(op);
        if (!e) {
            stop("unknown instruction %08x at %016llx", op, static_cast<unsigned long long>(cia));
            break;
        }
        if (census) ++(*census)[e];
        if (trace && cycles >= trace_from) {
            --trace;
            char text[80];
            disassemble(op, cia, text, sizeof text);
            std::fprintf(stderr, "[ppc] %016llx  %08x  %s\n", static_cast<unsigned long long>(cia), op, text);
        }
        if (hit_count && hits_left) [[unlikely]] {
            for (u32 i = 0; i < hit_count; ++i)
                if (hit_pcs[i] == cia) {
                    if (hits_unique && !hits_seen.insert(cia * 0x9E3779B97F4A7C15ull ^ regs.lr * 0xC2B2AE3D27D4EB4Full ^ regs.gpr[3]).second) continue;
                    --hits_left;
                    std::fprintf(stderr, "[ppc hit] pir %u pc %016llx lr %016llx r3 %016llx r4 %016llx r11 %016llx msr %016llx (%llu cycles)\n",
                                 regs.pir, static_cast<unsigned long long>(cia), static_cast<unsigned long long>(regs.lr),
                                 static_cast<unsigned long long>(regs.gpr[3]), static_cast<unsigned long long>(regs.gpr[4]),
                                 static_cast<unsigned long long>(regs.gpr[11]), static_cast<unsigned long long>(regs.msr),
                                 static_cast<unsigned long long>(cycles));
                    for (u32 r = 0; r < 32; r += 8)
                        std::fprintf(stderr, "[ppc hit]   r%-2u %llx %llx %llx %llx %llx %llx %llx %llx\n", r,
                                     static_cast<unsigned long long>(regs.gpr[r]), static_cast<unsigned long long>(regs.gpr[r + 1]),
                                     static_cast<unsigned long long>(regs.gpr[r + 2]), static_cast<unsigned long long>(regs.gpr[r + 3]),
                                     static_cast<unsigned long long>(regs.gpr[r + 4]), static_cast<unsigned long long>(regs.gpr[r + 5]),
                                     static_cast<unsigned long long>(regs.gpr[r + 6]), static_cast<unsigned long long>(regs.gpr[r + 7]));
                    // The FPRs as doubles, and CR.
                    std::fprintf(stderr, "[ppc hit]   cr %08x", static_cast<unsigned>(regs.cr_value()));
                    for (u32 f = 0; f < 32; ++f)
                        if (regs.fpr[f]) std::fprintf(stderr, " f%u=%.9g", f, std::bit_cast<double>(regs.fpr[f]));
                    std::fprintf(stderr, "\n");
                }
        }
        regs.pc = next_address(cia + 4);
        abandonable = true;
        try {
            e->exec(*this, op);
        } catch (const interrupt_taken &) {
            // The access that faulted set the interrupt up; the instruction is abandoned.
        }
        abandonable = false;
        if (stopped) {
            // The machine refused an access: the instruction did not complete.
            regs.pc = cia;
            break;
        }
        ++done;
        ++cycles;
        if (charge) [[unlikely]] {
            // A host call's cycles (op_hostcall), as the instructions its guest code would have run.
            const u64 before = cycles;
            done += charge;
            cycles += charge;
            charge = 0;
            if (own_time)
                if (const u64 ticks = (cycles >> 6) - (before >> 6)) {
                    shared->tick(ticks);
                    tick(ticks);
                }
        }
        if (ee_check) [[unlikely]] {
            ee_check = false;
            if (mem.external_check) mem.external_check(mem.ctx, *this);
        }
        // The time base runs at 1/64 of the 3.2 GHz core clock (50 MHz); one cycle an instruction
        // until there is a timing model.
        if (own_time && (cycles & 63) == 0) {
            shared->tick();
            tick();
        }
    }
    return done;
}

void core::msr_written() {
    const u64 m = regs.msr;
    if (m & MSR_EE) {
        report_unmodelled("ppc MSR", "EE set: external and decrementer interrupts are taken where the machine asks (its slices' starts and after EE is set)");
        ee_check = true;
    }
    if (m & MSR_PR) report_unmodelled("ppc MSR", "PR set: problem state's privilege checks are not modelled");
    if (!(m & MSR_HV)) report_unmodelled("ppc MSR", "HV clear: supervisor state is not told apart from hypervisor");
}

// SPRs the core keeps but whose effect on the machine is not modelled: each value written is reported.
static const char *unmodelled_spr(u32 spr) {
    switch (spr) {
        case 310: return "HDEC (no hypervisor decrementer exception)";
        case 318: return "LPCR";
        case 319: return "LPIDR";
        case 921: return "TSCR (thread dispatch, wake-up and priority controls: one thread runs, alone)";
        case 922: return "TTR (the forward-progress timeout between the two threads: one thread runs, alone)";
        case 946: return "TLB_Index_Hint (read-only; the write is kept, no TLB miss sets it)";
        case 950: return "SPR 950 (no PPE register is documented there)";
        case 951: return "TLB_RMT (replacement is not modelled: software loads every entry)";
        case 952: case 953: case 954: case 955: case 956: case 957:
            return "a data address range register (DRSR, DRMR, DCIDR 0-1: cache replacement classes, no caches modelled)";
        case 976: case 977: case 978: case 979: case 980: case 981:
            return "an instruction address range register (IRSR, IRMR, ICIDR 0-1: cache replacement classes, no caches modelled)";
        case 1008: return "HID0";
        case 1009: return "HID1";
        case 1012: return "HID4";
        case 1017: return "HID6 (only its large page sizes, LB, are modelled)";
        default: return nullptr;
    }
}

// Book III's SPR numbers. Those the boot chain is not seen to use stop the CPU, so each new one is
// added knowingly.
bool core::read_spr(u32 spr, u64 &v) {
    switch (spr) {
        case 1: v = regs.xer; return true;
        case 8: v = regs.lr; return true;
        case 9: v = regs.ctr; return true;
        case 18: v = regs.dsisr; return true;
        case 19: v = regs.dar; return true;
        case 22: v = read_dec(); return true;
        case 26: v = regs.srr0; return true;
        case 27: v = regs.srr1; return true;
        // CTRL: CT says which of the core's threads reads it.
        case 136: v = shared->ctrl | (second_thread ? 0x40000000u : 0x80000000u); return true;
        case 268: v = read_tb(); return true;
        case 269: v = read_tb() >> 32; return true;
        case 272: case 273: case 274: case 275: v = regs.sprg[spr - 272]; return true;
        case 287: v = pvr; return true;
        case 304: case 305: v = regs.hsprg[spr - 304]; return true;
        case 310: v = shared->hdec; return true;
        case 313: v = shared->hrmor_staged ? shared->hrmor_next : shared->hrmor; return true;
        case 314: v = regs.hsrr0; return true;
        case 315: v = regs.hsrr1; return true;
        case 318: v = shared->lpcr; return true;
        case 319: v = shared->lpidr; return true;
        case 921: v = shared->tscr; return true;
        case 922: v = shared->ttr; return true;
        case 946: case 947: case 948: case 949: case 950: case 951: v = regs.tlb_access[spr - 946]; return true;
        // The PPE's address range registers (names: the Xenon emulator's SPR list, documentation only),
        // kept as written; no source gives their power-on values.
        case 952: case 953: case 954: case 955: case 956: case 957:
        case 976: case 977: case 978: case 979: case 980: case 981: {
            const u32 n = spr < 976 ? spr - 952 : spr - 976 + 6;
            if (!(regs.range_written & (1u << n))) {
                stop("mfspr %u: an address range register read before written: its power-on value has no source", spr);
                return false;
            }
            v = regs.address_range[n];
            return true;
        }
        case 1008: v = shared->hid[0]; return true;
        case 1009: v = shared->hid[1]; return true;
        case 1012: v = shared->hid[4]; return true;
        case 1017: v = shared->hid[6]; return true;
        case 1023: v = regs.pir; return true;
        default:
            stop("mfspr of SPR %u at %016llx", spr, static_cast<unsigned long long>(cia));
            return false;
    }
}

bool core::write_spr(u32 spr, u64 v) {
    if (const char *what = unmodelled_spr(spr)) report_unmodelled("ppc mtspr, kept but no effect modelled", what, v);
    switch (spr) {
        case 1: regs.xer = static_cast<u32>(v); return true;
        case 8: regs.lr = v; return true;
        case 9: regs.ctr = v; return true;
        case 18: regs.dsisr = v; return true;
        case 19: regs.dar = v; return true;
        case 22:
            // Software changing bit 0 from 0 to 1 also raises the exception (Book III 7.3.4).
            if (!(read_dec() >> 31) && (v >> 31 & 1)) {
                std::atomic_ref<bool>(dec_pending).store(true, std::memory_order_release);
                hint_interrupt();
            }
            std::atomic_ref<u32>(regs.dec).store(static_cast<u32>(v), std::memory_order_relaxed);
            if (dec_live) {
                dec0 = static_cast<u32>(v);
                dec_tb0 = read_tb();
                dec_deadline = dec_tb0 + dec0 + 1;
                if (mem.dec_written) mem.dec_written(mem.ctx, *this);
            }
            return true;
        case 26: regs.srr0 = v; return true;
        case 27: regs.srr1 = v; return true;
        case 152:
            if (mem.ctrl_written) mem.ctrl_written(mem.ctx, *this, static_cast<u32>(v));
            else report_unmodelled("ppc mtspr, kept but no effect modelled", "CTRL (no machine runs the threads)", v);
            return true;
        case 272: case 273: case 274: case 275: regs.sprg[spr - 272] = v; return true;
        case 284: shared->tb = (shared->tb & 0xffffffff00000000ull) | (v & 0xffffffffull); return true;
        case 285: shared->tb = (shared->tb & 0xffffffffull) | (v << 32); return true;
        case 304: case 305: regs.hsprg[spr - 304] = v; return true;
        case 310: shared->hdec = static_cast<u32>(v); return true;
        case 313:
            shared->hrmor_next = v;
            shared->hrmor_staged = true;
            return true;
        case 314: regs.hsrr0 = v; return true;
        case 315: regs.hsrr1 = v; return true;
        // (Which bits changed go with it: the machine starts a new generation only for those its
        // translations depend on.)
        case 318: { const u64 changed = shared->lpcr ^ v; shared->lpcr = v; mapping_changed({mapping_change::context, 0, 318, changed}); return true; }
        case 319: { const u64 changed = shared->lpidr ^ v; shared->lpidr = v; mapping_changed({mapping_change::context, 0, 319, changed}); return true; }
        // Unimplemented bits read back as zero.
        case 921: shared->tscr = v & 0xfffff000ull; return true;
        case 922: shared->ttr = v & 0xfffffull; return true;
        case 952: case 953: case 954: case 955: case 956: case 957:
        case 976: case 977: case 978: case 979: case 980: case 981: {
            const u32 n = spr < 976 ? spr - 952 : spr - 976 + 6;
            regs.address_range[n] = v;
            regs.range_written |= 1u << n;
            return true;
        }
        // The TLB: 947 (index), 949 (RPN), then 948 (VPN), whose write commits the entry.
        case 946: case 947: case 948: case 949: case 950: case 951:
            regs.tlb_access[spr - 946] = v;
            if (spr == 947) tlb_select();
            if (spr == 948) tlb_commit();
            return true;
        case 1008: shared->hid[0] = v; return true;
        case 1009: shared->hid[1] = v; return true;
        case 1012: shared->hid[4] = v; return true;
        case 1017: { const u64 changed = shared->hid[6] ^ v; shared->hid[6] = v; mapping_changed({mapping_change::context, 0, 1017, changed}); return true; }
        default:
            stop("mtspr to SPR %u at %016llx", spr, static_cast<unsigned long long>(cia));
            return false;
    }
}

} // namespace PPC
