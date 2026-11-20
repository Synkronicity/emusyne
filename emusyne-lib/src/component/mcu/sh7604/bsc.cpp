#include "sh7604.h"

namespace SH7604 {

void BSC::reset()
{
    if (scheduler) scheduler->delete_if_exist(sch_id);
    sch_running = false;
    BCR1 = (is_master ? 0 : 0x8000) | 0x03F0;
    BCR2 = 0x00FC;
    WCR = 0xAAFF;
    MCR = 0;
    RTCSR.u = 0;
    RTCNT = 0;
    RTCOR = 0;
    latch_mclk = now_mclk();
}

u8 BSC::read_RTCNT() const
{
    if (RTCSR.CKS == 0 || !scheduler) return RTCNT;
    u32 shift = REF_SHIFT[RTCSR.CKS];
    u64 ticks = ((now_mclk() - latch_mclk) * mclk_div / mclk_mul) >> shift;
    u32 period = static_cast<u32>(RTCOR) + 1;
    return static_cast<u8>((static_cast<u64>(RTCNT) + ticks) % period);
}

void BSC::relatch()
{
    RTCNT = read_RTCNT();
    latch_mclk = now_mclk();
}

void BSC::reschedule()
{
    if (!scheduler) return;
    scheduler->delete_if_exist(sch_id);
    if (RTCSR.CKS == 0) return;
    u32 shift = REF_SHIFT[RTCSR.CKS];
    u32 period = static_cast<u32>(RTCOR) + 1;
    u32 ticks = period - static_cast<u32>(RTCNT);
    u64 mclk = (static_cast<u64>(ticks) << shift) * mclk_mul / mclk_div;
    next_event_at = latch_mclk + mclk;
    u64 now = now_mclk();
    if (next_event_at <= now) next_event_at = now + 1;
    sch_id = scheduler->only_add_abs(static_cast<i64>(next_event_at), 0, this, ref_cb, &sch_running);
}

void BSC::on_event()
{
    RTCSR.CMF = 1;
    if (RTCSR.CMIE) cpu->interrupt_pend(IRQ_ref_rcmi, 1);
    RTCNT = 0;
    latch_mclk = next_event_at;
    reschedule();
}

void BSC::ref_cb(void *ptr, u64, u64, u32)
{
    static_cast<BSC *>(ptr)->on_event();
}

u64 BSC::read(u32 addr, u8, bool *success)
{
    switch (addr) {
        case 0xFFFFFFE0: return BCR1;
        case 0xFFFFFFE4: return BCR2;
        case 0xFFFFFFE8: return WCR;
        case 0xFFFFFFEC: return MCR;
        case 0xFFFFFFF0: return RTCSR.u;
        case 0xFFFFFFF4: return read_RTCNT();
        case 0xFFFFFFF8: return RTCOR;
        default: break;
    }
    *success = false;
    return 0;
}

void BSC::write(u32 addr, u8, u64 val, bool *success)
{
    if ((val >> 16) != 0xA55A) return;
    u16 data = static_cast<u16>(val);

    switch (addr) {
        case 0xFFFFFFE0: BCR1 = (BCR1 & 0x8000) | (data & 0x1FF7); return;
        case 0xFFFFFFE4: BCR2 = data & 0x00FC; return;
        case 0xFFFFFFE8: WCR = data; return;
        case 0xFFFFFFEC: MCR = data & 0xFEFC; return;
        case 0xFFFFFFF0: {
            relatch();
            u16 cmf = (RTCSR.CMF && (data & 0x80)) ? 0x80 : 0;
            RTCSR.u = (data & 0x78) | cmf;
            if (!RTCSR.CMF) cpu->interrupt_pend(IRQ_ref_rcmi, 0);
            reschedule();
            return;
        }
        case 0xFFFFFFF4:
            relatch();
            RTCNT = static_cast<u8>(data);
            reschedule();
            return;
        case 0xFFFFFFF8:
            relatch();
            RTCOR = static_cast<u8>(data);
            reschedule();
            return;
        default: break;
    }
    *success = false;
}

}
