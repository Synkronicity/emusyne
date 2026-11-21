#include <cstdlib>

#include <cassert>
#include <unordered_set>

#include "helpers/debugger/debuggerdefs.h"
#include "helpers/debugger/debugger.h"

#include "debug_log.h"
#include "sh4.h"
#include "interrupts.h"

namespace dc_fastmem { void hostmmu_forensic_dump(u32 guest_pc, u32 guest_tea, u32 expevt); }

namespace SH4 {

void core::IRQ_set_highest_priority()
{
    interrupt_highest_priority = 0;
    for (u32 i = 0; i < SH4I_NUM; i++) {
        if (interrupt_map[i]->raised) {
            interrupt_highest_priority = interrupt_map[i]->priority;
            break;
        }
    }
}


void core::exec_interrupt()
{
    regs.SPC = regs.PC;
    regs.SSR = regs.SR_get();
    regs.SGR = regs.R[15];

    u32 old_SR = regs.SR_get();

    regs.SR_set(old_SR | (1 << 30) | (1 << 29) | (1 << 28));

    regs.PC = regs.VBR + 0x00000600;
}

// General exception entry: same save sequence as an interrupt, SPC/SSR/SGR then SR.MD|RB|BL=1,
// but sets EXPEVT and jumps to VBR+offset. SPC points to the faulting instruction's VA, and RTE
// retries it after the handler refills the TLB.
void core::raise_exception(u32 expevt, u32 vector_offset)
{
#if DC_FD_COUNT
    if (expevt == 0x800u) {
        {
            dbg_fd800++;
            static std::unordered_set<u32> seen_pcs;
            if (seen_pcs.insert(regs.PC).second) dbg_fd800_pcs = seen_pcs.size();
            if ((dbg_fd800 & 0x3FF) == 1) fprintf(stderr, "[fd-count] 0x800 raises=%llu distinct-PCs=%llu arms=%llu traps=%llu divert-ins=%llu (pc=%08x)\n",
                        (unsigned long long)dbg_fd800, (unsigned long long)dbg_fd800_pcs,
                        (unsigned long long)dbg_fd_windows, (unsigned long long)dbg_fd_traps,
                        (unsigned long long)dbg_fd_interp_ins, regs.PC);
        }
    }
#endif
    // expevt: 040/060 TLB miss r/w, 0A0/0C0 protection r/w, 0E0/100 address error r/w.
    if (regs.TEA < 0x1000 &&
        (expevt == 0x040 || expevt == 0x060 || expevt == 0x0A0 || expevt == 0x0C0 ||
         expevt == 0x0E0 || expevt == 0x100)) {
        dbg_nullfaults++;
#if defined(_WIN32) && DC_HOSTMMU_DIAG
        static i32 forensic_dumps = 0;
        if (forensic_dumps < 3) {
            forensic_dumps++;
            ::dc_fastmem::hostmmu_forensic_dump(regs.PC, regs.TEA, expevt);
        }
#endif
    }
#if DC_LOCKSTEP_DIAG
    if (tlb_diag) fprintf(tlb_diag, "E ev=%03x pc=%08x cyc=%llu\n", expevt, regs.PC, (unsigned long long)*tmu.master_cycles);
#endif
#if SH4_RPIN_AUDIT
    if (in_native) g_rpin_audit[2]++;
#endif
    regs.SPC = regs.PC;
    regs.SSR = regs.SR_get();
    regs.SGR = regs.R[15];
    regs.SR_set(regs.SR_get() | (1 << 30) | (1 << 29) | (1 << 28)); // MD, RB, BL
    regs.EXPEVT = expevt;
    regs.PC = regs.VBR + vector_offset;
}

template<bool do_debug>
void core::interrupt() {
    halted = 0;
    //sh4dbgloglog(trace.exception_id, DBGLS_TRACE, "IRQ PRIO:%d IMASK:%d", interrupt_highest_priority, regs.SR.IMASK);
        //dbg_printf("\nIRQ PRIO:%d IMASK:%d", interrupt_highest_priority, regs.SR.IMASK);
    //}
    IRQ_SOURCE* src = nullptr;
    for (u32 i = 0; i < SH4I_NUM; i++) {
        if (interrupt_map[i]->raised) {
            src = interrupt_map[i];
            break;
        }
    }
    assert(src);
    //printf("\nIRQ! SRC %d", src->source);
    regs.INTEVT = src->intevt;
    if (src->source != IRQ_irl) src->raised = 0; // IRL is de-asserted externally
    IRQ_set_highest_priority();
    if constexpr (do_debug) {
        if (dbg.dvptr && dbg.dvptr->ids_enabled[trace.irq_id]) {
            sh4dbgloglog(trace.irq_id, DBGLS_TRACE, "IRQ %s @ PC %08x", IRQ_NAMES[src->source], regs.PC);
        }
    }
    exec_interrupt();
}

template void core::interrupt<false>();
template void core::interrupt<true>();

void core::select_debug_handlers(bool do_debug)
{
    interrupt_handler = do_debug ? &core::interrupt<true> : &core::interrupt<false>;
}

// -1 if we're good. 0 if we're bad. +1 if we need to swap
static int compare_sh4i(const void *lhs, const void *rhs)
{
    auto *left = static_cast<const IRQ_SOURCE *>(lhs);
    auto *right = static_cast<const IRQ_SOURCE *>(rhs);
    if (left->priority > right->priority) return -1;
    if (left->priority == right->priority) {
        if (left->sub_priority > right->sub_priority) return -1;
        if (left->sub_priority == right->sub_priority) return 0;
        return 1;
    }
    return 1;
}

    static void bubble_sort(void *ptrs[], u8 count, int (*compare_func)(const void *lhs, const void *rhs))
{
    if (count < 2) return;

    bool swapped;
    void *ptr_tmp;

    do {
        swapped = false;

        const u32 limit = static_cast<u32>(count) - 1;
        for (u32 i = 0; i < limit; i++) {
            if (compare_func(ptrs[i], ptrs[i + 1]) > 0) {
                ptr_tmp = ptrs[i];
                ptrs[i] = ptrs[i + 1];
                ptrs[i + 1] = ptr_tmp;
                swapped = true;
            }
        }
    } while (swapped);
}

void core::sort_interrupts()
{
    bubble_sort(reinterpret_cast<void **>(&interrupt_map), SH4I_NUM, &compare_sh4i);
}


void core::set_IRL(u32 level)
{
    interrupt_sources[IRQ_irl].priority = (~level) & 15;
    interrupt_sources[IRQ_irl].raised = (interrupt_sources[IRQ_irl].priority > 0) ? 1 : 0;
    interrupt_sources[IRQ_irl].intevt = 0x200 + (level * 0x20);
    sort_interrupts();
    IRQ_set_highest_priority();
    irq_recheck();
}

// A write to ICR, IPRA, IPRB or IPRC
void core::IPR_update()
{
    //TODO if (regs.ICR)
#define SS(src, prior) interrupt_sources[src].priority = prior
    SS(IRQ_hitachi_udi, regs.IPRC.UDI);
    SS(IRQ_gpio_gpioi, regs.IPRC.GPIO);
    SS(IRQ_dmac_dmte0, regs.IPRC.DMAC);
    SS(IRQ_dmac_dmte1, regs.IPRC.DMAC);
    SS(IRQ_dmac_dmte2, regs.IPRC.DMAC);
    SS(IRQ_dmac_dmte3, regs.IPRC.DMAC);
    SS(IRQ_dmac_dmae, regs.IPRC.DMAC);
    SS(IRQ_tmu0_tuni0, regs.IPRA.TMU0);
    SS(IRQ_tmu1_tuni1, regs.IPRA.TMU1);
    SS(IRQ_tmu2_tuni2, regs.IPRA.TMU2);
    SS(IRQ_tmu2_ticpi2, regs.IPRA.TMU2);
    SS(IRQ_rtc_ati, regs.IPRA.RTC);
    SS(IRQ_rtc_pri, regs.IPRA.RTC);
    SS(IRQ_rtc_cui, regs.IPRA.RTC);
    SS(IRQ_sci1_eri, regs.IPRB.SCI1);
    SS(IRQ_sci1_rxi, regs.IPRB.SCI1);
    SS(IRQ_sci1_txi, regs.IPRB.SCI1);
    SS(IRQ_sci1_tei, regs.IPRB.SCI1);
    SS(IRQ_scif_eri, regs.IPRC.SCIF);
    SS(IRQ_scif_rxi, regs.IPRC.SCIF);
    SS(IRQ_scif_bri, regs.IPRC.SCIF);
    SS(IRQ_scif_txi, regs.IPRC.SCIF);
    SS(IRQ_wdt_iti, regs.IPRB.WDT);
    SS(IRQ_ref_rcmi, regs.IPRB.REF);
    SS(IRQ_ref_rovi, regs.IPRB.REF);
#undef SS
    sort_interrupts();
    IRQ_set_highest_priority();
    irq_recheck();
}


void init_interrupt_struct(IRQ_SOURCE interrupt_sources[], IRQ_SOURCE* interrupt_map[])
{
#define SS(src, prior, sub_prior, intea) { interrupt_sources[src] = (IRQ_SOURCE) {.source = src, .priority = prior, .sub_priority = sub_prior, .intevt = intea }; interrupt_map[src] = &interrupt_sources[src]; }
    SS(IRQ_nmi, 16, 0, 0x1C0);
    SS(IRQ_irl, 1, 0, 0x200); // this will dynamically change
    SS(IRQ_hitachi_udi, 0, 0, 0x600);
    SS(IRQ_gpio_gpioi, 0, 0, 0x620);
    SS(IRQ_dmac_dmte0, 0, 4, 0x640);
    SS(IRQ_dmac_dmte1, 0, 3, 0x660);
    SS(IRQ_dmac_dmte2, 0, 2, 0x680);
    SS(IRQ_dmac_dmte3, 0, 1, 0x6A0);
    SS(IRQ_dmac_dmae, 0, 0, 0x6C0);
    SS(IRQ_tmu0_tuni0, 0, 0, 0x400);
    SS(IRQ_tmu1_tuni1, 0, 0, 0x420);
    SS(IRQ_tmu2_tuni2, 0, 4, 0x440);
    SS(IRQ_tmu2_ticpi2, 0, 0, 0x460);
    SS(IRQ_rtc_ati, 0, 2, 0x480);
    SS(IRQ_rtc_pri, 0, 1, 0x4A0);
    SS(IRQ_rtc_cui, 0, 0, 0x4C0);
    SS(IRQ_sci1_eri, 0, 3, 0x4E0);
    SS(IRQ_sci1_rxi, 0, 2, 0x500);
    SS(IRQ_sci1_txi, 0, 1, 0x520);
    SS(IRQ_sci1_tei, 0, 0, 0x540);
    SS(IRQ_scif_eri, 0, 3, 0x700);
    SS(IRQ_scif_rxi, 0, 2, 0x720);
    SS(IRQ_scif_bri, 0, 1, 0x740);
    SS(IRQ_scif_txi, 0, 0, 0x760);
    SS(IRQ_wdt_iti, 0, 0, 0x560);
    SS(IRQ_ref_rcmi, 0, 1, 0x580);
    SS(IRQ_ref_rovi, 0, 0, 0x5A0);
#undef SS
}


void core::interrupt_pend(IRQ_SOURCES source, u32 onoff)
{
    interrupt_sources[source].raised = onoff > 0 ? 1 : 0;
    IRQ_set_highest_priority();
    irq_recheck();
};

void core::irq_recheck()
{
    if (!((regs.SR.BL == 0) && (interrupt_highest_priority > regs.SR.IMASK))) return;
    if (in_instruction) {
        if (scheduler && !irq_check_sched)
            scheduler->only_add_abs(scheduler->current_time(), 0, this, &sch_check_irq, &irq_check_sched);
        return;
    }
    (this->*interrupt_handler)();
}

void core::sch_check_irq(void *bound_ptr, u64 key, u64 current_clock, u32 jitter)
{
    auto *th = static_cast<core *>(bound_ptr);
    if ((th->regs.SR.BL == 0) && (th->interrupt_highest_priority > th->regs.SR.IMASK)) (th->*th->interrupt_handler)();
}

}