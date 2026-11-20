#include "sh7604.h"

namespace SH7604 {

u64 SCI::read(u32 addr, u8 sz, bool *success)
{
    switch (addr) {
        case 0xFFFFFE00: return SMR;
        case 0xFFFFFE01: return BRR;
        case 0xFFFFFE02: return SCR.u;
        case 0xFFFFFE03: return TDR;
        case 0xFFFFFE04: ssr_read_mask = SSR.u; return SSR.u;
        case 0xFFFFFE05: {
            u8 v = RDR;
            SSR.RDRF = 0;
            cpu->interrupt_pend(IRQ_sci_rxi, 0);
            return v;
        }
        default: break;
    }
    if (sz == 2) {
        bool a = true, b = true;
        u64 hi = read(addr, 1, &a), lo = read(addr + 1, 1, &b);
        if (a && b) return (hi << 8) | lo;
    }
    *success = false;
    return 0;
}

void SCI::write(u32 addr, u8 sz, u64 val, bool *success)
{
    u8 v = static_cast<u8>(val);
    switch (addr) {
        case 0xFFFFFE00: SMR = v; return;
        case 0xFFFFFE01: BRR = v; return;
        case 0xFFFFFE02:
            SCR.u = v;
            if (SCR.TIE && SSR.TDRE) cpu->interrupt_pend(IRQ_sci_txi, 1);
            if (SCR.TEIE && SSR.TEND) cpu->interrupt_pend(IRQ_sci_tei, 1);
            if (SCR.RIE && SSR.RDRF) cpu->interrupt_pend(IRQ_sci_rxi, 1);
            if (SCR.RIE && (SSR.ORER || SSR.FER || SSR.PER))
                cpu->interrupt_pend(IRQ_sci_eri, 1);
            return;
        case 0xFFFFFE03:
            TDR = v;
            return;
        case 0xFFFFFE04: {
            bool start_tx = (ssr_read_mask & 0x80) && !(v & 0x80) && SSR.TDRE;
            u8 clr = static_cast<u8>(~v & SSR.u & ssr_read_mask & 0x78);
            SSR.u &= ~clr;
            ssr_read_mask &= v;
            SSR.MPBT = v & 1;
            if (!SSR.RDRF) cpu->interrupt_pend(IRQ_sci_rxi, 0);
            if (!(SSR.ORER || SSR.FER || SSR.PER)) cpu->interrupt_pend(IRQ_sci_eri, 0);
            if (start_tx) {
                SSR.TDRE = 0;
                if (SCR.TE) transmit(TDR);
            }
            return;
        }
        case 0xFFFFFE05: return;
        default: break;
    }
    if (sz == 2) {
        bool a = true, b = true;
        write(addr, 1, (val >> 8) & 0xFF, &a);
        write(addr + 1, 1, val & 0xFF, &b);
        if (a && b) return;
    }
    *success = false;
}

void SCI::transmit(u8 data)
{
    SSR.TDRE = 1;
    SSR.TEND = 1;

    if (peer && peer->SCR.RE) {
        if (peer->SSR.RDRF) {
            peer->SSR.ORER = 1;
            if (peer->SCR.RIE) peer->cpu->interrupt_pend(IRQ_sci_eri, 1);
        } else {
            peer->RDR = data;
            peer->SSR.RDRF = 1;
            if (peer->SCR.RIE) peer->cpu->interrupt_pend(IRQ_sci_rxi, 1);
        }
    }

    if (SCR.TIE) cpu->interrupt_pend(IRQ_sci_txi, 1);
    if (SCR.TEIE) cpu->interrupt_pend(IRQ_sci_tei, 1);
}

}
