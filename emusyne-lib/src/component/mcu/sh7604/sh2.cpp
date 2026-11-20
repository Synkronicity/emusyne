#include <cstring>
#include <cassert>
#include <cstdio>
#include <cstdlib>

#include "helpers/debugger/debugger.h"
#include "helpers/serialize/serialize.h"
#include "sh7604.h"

namespace SH7604 {

static constexpr u32 SR_MASK = 0x000003F3;

void REGS::SR_set(u32 val)
{
    SR.u = val & SR_MASK;
}

u32 REGS::SR_get() const
{
    return SR.u & SR_MASK;
}

static bool irq_before(const IRQ_SOURCE *a, const IRQ_SOURCE *b)
{
    return a->priority != b->priority ? a->priority > b->priority : a->sub_priority > b->sub_priority;
}

void core::IRQ_set_highest_priority()
{
    interrupt_highest_priority = 0;
    for (u32 i = 0; i < SH2I_NUM; i++) {
        if (interrupt_map[i]->raised) {
            interrupt_highest_priority = interrupt_map[i]->priority;
            break;
        }
    }
    update_irq_line();
}

void core::sort_interrupts()
{
    for (u32 i = 1; i < SH2I_NUM; i++) {
        IRQ_SOURCE *x = interrupt_map[i];
        u32 j = i;
        for (; j > 0 && irq_before(x, interrupt_map[j - 1]); j--) interrupt_map[j] = interrupt_map[j - 1];
        interrupt_map[j] = x;
    }
}

template<bool do_debug>
void core::exec_interrupt(IRQ_SOURCE *src)
{
    // manual Table 5.8: IRL response = 10 + m1+m2+m3 states; m1-m3 are the two
    // stack writes and the vector read
    static constexpr i32 INTERRUPT_ENTRY_STATES = 10;

    bool ok = true;
    regs.R[15] -= 4;
    bus_write<4, do_debug>(regs.R[15], static_cast<u64>(regs.SR_get()), &ok);
    regs.R[15] -= 4;
    bus_write<4, do_debug>(regs.R[15], static_cast<u64>(regs.PC), &ok);

    u32 new_sr = regs.SR_get();
    new_sr = (new_sr & ~(0xFu << 4)) | ((src->priority & 0xF) << 4);
    regs.SR_set(new_sr);

    regs.PC = static_cast<u32>(bus_read<4, do_debug>(regs.VBR + src->intevt, &ok));

    const i32 dc = INTERRUPT_ENTRY_STATES + waitstates;
    cycles -= dc;
    sh2_clk += static_cast<u64>(dc);
    ma_until = sh2_clk;
    ma_this = false;
    ma_tail = 0;
    waitstates = 0;
}

template<bool do_debug>
void core::interrupt()
{
    IRQ_SOURCE *src = nullptr;
    for (u32 i = 0; i < SH2I_NUM; i++) {
        if (interrupt_map[i]->raised) {
            src = interrupt_map[i];
            break;
        }
    }
    assert(src);

    if (src->source != IRQ_irl) src->raised = 0;
    IRQ_set_highest_priority();

    if constexpr (do_debug) {
        if (dbg.dvptr && dbg.dvptr->ids_enabled[trace.irq_id]) {
            dbg.dvptr->add_printf(trace.irq_id, *trace.cycles, DBGLS_TRACE, "IRQ %s @ PC %08x", IRQ_NAMES[src->source], regs.PC);
        }
    }

    exec_interrupt<do_debug>(src);
    update_irq_line();
}

void core::set_IRL(u32 level)
{
    interrupt_sources[IRQ_irl].priority = level;
    interrupt_sources[IRQ_irl].raised = (level > 0) ? 1 : 0;
    interrupt_sources[IRQ_irl].intevt = (0x40 + (level >> 1)) * 4;
    sort_interrupts();
    IRQ_set_highest_priority();
}

void core::IPR_update()
{
    u32 divu_pri = (regs.IPRA >> 12) & 0xF;
    u32 dmac_pri = (regs.IPRA >> 8) & 0xF;
    u32 wdt_pri = (regs.IPRA >> 4) & 0xF;
    u32 sci_pri = (regs.IPRB >> 12) & 0xF;
    u32 frt_pri = (regs.IPRB >> 8) & 0xF;

#define SS(src, pri) interrupt_sources[src].priority = (pri)
    SS(IRQ_frt_ici, frt_pri);
    SS(IRQ_frt_ocia, frt_pri);
    SS(IRQ_frt_ocib, frt_pri);
    SS(IRQ_frt_ovi, frt_pri);
    SS(IRQ_sci_eri, sci_pri);
    SS(IRQ_sci_rxi, sci_pri);
    SS(IRQ_sci_txi, sci_pri);
    SS(IRQ_sci_tei, sci_pri);
    SS(IRQ_wdt_iti, wdt_pri);
    SS(IRQ_ref_rcmi, wdt_pri);
    SS(IRQ_ref_rovi, wdt_pri);
    SS(IRQ_divu_ovfi, divu_pri);
    SS(IRQ_dmac_dmte0, dmac_pri);
    SS(IRQ_dmac_dmte1, dmac_pri);
#undef SS
    sort_interrupts();
    IRQ_set_highest_priority();
}

void core::interrupt_pend(IRQ_SOURCES source, u32 onoff)
{
    interrupt_sources[source].raised = onoff > 0 ? 1 : 0;
    IRQ_set_highest_priority();
}

void init_interrupt_struct(IRQ_SOURCE interrupt_sources[], IRQ_SOURCE *interrupt_map[])
{
#define SS(src, pri, subpri, intevt_val) \
    { interrupt_sources[src] = (IRQ_SOURCE){ .source = src, .priority = pri, \
                                              .sub_priority = subpri, .intevt = intevt_val }; \
      interrupt_map[src] = &interrupt_sources[src]; }
    SS(IRQ_nmi, 16, 0, 11 * 4);
    SS(IRQ_irl, 0, 0, 0);
    SS(IRQ_divu_ovfi, 0, 0, 0);
    SS(IRQ_wdt_iti, 0, 2, 0);
    SS(IRQ_ref_rcmi, 0, 1, 0);
    SS(IRQ_ref_rovi, 0, 0, 0);
    SS(IRQ_sci_eri, 0, 3, 0);
    SS(IRQ_sci_rxi, 0, 2, 0);
    SS(IRQ_sci_txi, 0, 1, 0);
    SS(IRQ_sci_tei, 0, 0, 0);
    SS(IRQ_frt_ici, 0, 3, 0);
    SS(IRQ_frt_ocia, 0, 2, 0);
    SS(IRQ_frt_ocib, 0, 1, 0);
    SS(IRQ_frt_ovi, 0, 0, 0);
    SS(IRQ_dmac_dmte0, 0, 1, 0);
    SS(IRQ_dmac_dmte1, 0, 0, 0);
#undef SS
}

void core::trace_format(ins_t *ins)
{
    if (!dbg.dvptr) return;
    if (!dbg.dvptr->ids_enabled[dbg.dv_id]) return;

    dbg.dvptr->add_printf(dbg.dv_id, *trace.cycles, DBGLS_TRACE, "%08x  %s", regs.PC, disassembled[ins->opcode]);

    trace.str.quickempty();
    bool sp = false;
    if (ins->Rn != 0xFF) {
        sp = true;
        trace.str.sprintf("R%02d:%08x", ins->Rn, regs.R[ins->Rn]);
    }
    if (ins->Rm != 0xFF) {
        if (sp) trace.str.sprintf("  ");
        sp = true;
        trace.str.sprintf("R%02d:%08x", ins->Rm, regs.R[ins->Rm]);
    }
    if (sp) trace.str.sprintf("  ");
    trace.str.sprintf("IMASK:%x  HIGHEST:%x  T:%d", regs.SR.IMASK, interrupt_highest_priority, regs.SR.T);
    dbg.dvptr->extra_printf("%s", trace.str.ptr);
}

u64 core::ma_read(u32 addr, u8, bool *success)
{
    switch (addr) {
        case 0xFFFFFE60: return regs.IPRB;
        case 0xFFFFFE62: return regs.VCRA;
        case 0xFFFFFE64: return regs.VCRB;
        case 0xFFFFFE66: return regs.VCRC;
        case 0xFFFFFE68: return regs.VCRD;
        case 0xFFFFFEE0: return regs.ICR;
        case 0xFFFFFEE2: return regs.IPRA;
        case 0xFFFFFEE4: return regs.VCRWDT;
        case 0xFFFFFF0C: return regs.VCRDIV;
        case 0xFFFFFFA0: return regs.VCRDMA0;
        case 0xFFFFFFA8: return regs.VCRDMA1;
        default: break;
    }
    *success = false;
    return 0;
}

void core::ma_write(u32 addr, u8, u64 val, bool *success)
{
    switch (addr) {
        case 0xFFFFFEE0: {
            regs.ICR = static_cast<u16>((regs.ICR & 0x8000) | (val & 0x0101));
            return;
        }
        case 0xFFFFFEE2: {
            regs.IPRA = static_cast<u16>(val);
            IPR_update();
            return;
        }
        case 0xFFFFFE60: {
            regs.IPRB = static_cast<u16>(val);
            IPR_update();
            return;
        }
        case 0xFFFFFE62: {
            regs.VCRA = static_cast<u16>(val & 0x7F7F);
            interrupt_sources[IRQ_sci_eri].intevt = ((val >> 8) & 0x7F) * 4;
            interrupt_sources[IRQ_sci_rxi].intevt = (val & 0x7F) * 4;
            return;
        }
        case 0xFFFFFE64: {
            regs.VCRB = static_cast<u16>(val & 0x7F7F);
            interrupt_sources[IRQ_sci_txi].intevt = ((val >> 8) & 0x7F) * 4;
            interrupt_sources[IRQ_sci_tei].intevt = (val & 0x7F) * 4;
            return;
        }
        case 0xFFFFFE66: {
            regs.VCRC = static_cast<u16>(val & 0x7F7F);
            interrupt_sources[IRQ_frt_ici].intevt = ((val >> 8) & 0x7F) * 4;
            interrupt_sources[IRQ_frt_ocia].intevt = (val & 0x7F) * 4;
            interrupt_sources[IRQ_frt_ocib].intevt = (val & 0x7F) * 4;
            return;
        }
        case 0xFFFFFE68: {
            regs.VCRD = static_cast<u16>(val & 0x7F00);
            interrupt_sources[IRQ_frt_ovi].intevt = ((val >> 8) & 0x7F) * 4;
            return;
        }
        case 0xFFFFFEE4: {
            regs.VCRWDT = static_cast<u16>(val & 0x7F7F);
            interrupt_sources[IRQ_wdt_iti].intevt = ((val >> 8) & 0x7F) * 4;
            interrupt_sources[IRQ_ref_rcmi].intevt = (val & 0x7F) * 4;
            interrupt_sources[IRQ_ref_rovi].intevt = (val & 0x7F) * 4;
            return;
        }
        case 0xFFFFFF0C: {
            regs.VCRDIV = static_cast<u32>(val);
            interrupt_sources[IRQ_divu_ovfi].intevt = (val & 0x7F) * 4;
            return;
        }
        case 0xFFFFFFA0: {
            regs.VCRDMA0 = static_cast<u16>(val & 0xFF);
            interrupt_sources[IRQ_dmac_dmte0].intevt = (val & 0xFF) * 4;
            return;
        }
        case 0xFFFFFFA8: {
            regs.VCRDMA1 = static_cast<u16>(val & 0xFF);
            interrupt_sources[IRQ_dmac_dmte1].intevt = (val & 0xFF) * 4;
            return;
        }
        default: break;
    }
    *success = false;
}

void core::setup_tracing(jsm_debug_read_trace &rt, u64 *trace_cycles_in)
{
    trace.ok = true;
    jsm_copy_read_trace(&read_trace, &rt);
    trace.cycles = trace_cycles_in;
}

#include "sh2_cached.h"

template void core::interrupt<false>();
template void core::interrupt<true>();
template void core::exec_interrupt<false>(IRQ_SOURCE *);
template void core::exec_interrupt<true>(IRQ_SOURCE *);
template void core::run_cycles_cached<false>(i32, u64);
template void core::run_cycles_cached<true>(i32, u64);

}
