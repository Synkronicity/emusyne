#include "sh7604.h"

namespace SH7604 {

void WDT::reset()
{
    if (scheduler) scheduler->delete_if_exist(sch_id);
    sch_running = false;
    WTCSR.u = 0x18;
    WTCNT = 0;
    RSTCSR.u = 0x1F;
    latch_mclk = now_mclk();
    ovf_read = false;
}

u8 WDT::read_WTCNT() const
{
    if (!WTCSR.TME || !scheduler) return WTCNT;
    u32 shift = SHIFT[WTCSR.CKS];
    u64 ticks = ((now_mclk() - latch_mclk) * mclk_div / mclk_mul) >> shift;
    return static_cast<u8>((static_cast<u64>(WTCNT) + ticks) & 0xFF);
}

void WDT::relatch()
{
    WTCNT = read_WTCNT();
    latch_mclk = now_mclk();
}

void WDT::reschedule()
{
    if (!scheduler) return;
    scheduler->delete_if_exist(sch_id);
    if (!WTCSR.TME) return;
    u32 shift = SHIFT[WTCSR.CKS];
    u32 ticks = 0x100 - static_cast<u32>(WTCNT);
    u64 mclk = (static_cast<u64>(ticks) << shift) * mclk_mul / mclk_div;
    next_event_at = latch_mclk + mclk;
    u64 now = now_mclk();
    if (next_event_at <= now) next_event_at = now + 1;
    sch_id = scheduler->only_add_abs(static_cast<i64>(next_event_at), 0, this, wdt_cb, &sch_running);
}

void WDT::on_event()
{
    if (WTCSR.WT_nIT) {
        RSTCSR.WOVF = 1;
    } else {
        WTCSR.OVF = 1;
        cpu->interrupt_pend(IRQ_wdt_iti, 1);
    }
    WTCNT = 0;
    latch_mclk = next_event_at;
    reschedule();
}

void WDT::wdt_cb(void *ptr, u64, u64, u32)
{
    static_cast<WDT *>(ptr)->on_event();
}

u64 WDT::read(u32 addr, u8, bool *success)
{
    switch (addr) {
        case 0xFFFFFE80: ovf_read = WTCSR.OVF; return WTCSR.u | 0x18;
        case 0xFFFFFE81: return read_WTCNT();
        case 0xFFFFFE83: return RSTCSR.u | 0x1F;
        default: break;
    }
    *success = false;
    return 0;
}

void WDT::write(u32 addr, u8 sz, u64 val, bool *success)
{
    if (sz != 2) { *success = false; return; }
    u8 key = static_cast<u8>(val >> 8);
    u8 data = static_cast<u8>(val);

    switch (addr) {
        case 0xFFFFFE80:
            relatch();
            if (key == 0xA5) {
                bool keep_ovf = (data & 0x80) || !ovf_read;
                WTCSR.u = (data & 0xE7);
                WTCSR.OVF = WTCSR.OVF && keep_ovf;
                ovf_read = ovf_read && (data & 0x80);
                if (!WTCSR.TME) { WTCNT = 0; WTCSR.OVF = 0; }
                reschedule();
            } else if (key == 0x5A) {
                WTCNT = data;
                reschedule();
            }
            return;
        case 0xFFFFFE82:
            if (key == 0xA5) RSTCSR.u = (data & 0x60);
            else if (key == 0x5A) RSTCSR.WOVF = 0;
            return;
        default: break;
    }
    *success = false;
}

}
