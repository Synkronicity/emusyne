#include "sh7604.h"

namespace SH7604 {

void FRT::reset()
{
    stop();
    TIER.u = 0x01;
    FTCSR.u = 0;
    OCRA = 0xFFFF;
    OCRB = 0xFFFF;
    TCR.u = 0;
    TOCR.u = 0;
    ICR = 0;
    frc_latched = 0;
    latch_mclk = scheduler ? scheduler->current_time() : 0;
    start();
}

void FRT::stop()
{
    if (!scheduler) return;
    catch_up_flags();
    scheduler->delete_if_exist(sch_id);
    frc_latched = read_FRC();
    latch_mclk = scheduler->current_time();
    flag_ticks_evaled = 0;
}

void FRT::start()
{
    if (scheduler && !stopped()) schedule_next();
}

void FRT::catch_up_flags()
{
    if (!scheduler || stopped() || irq_wanted()) return;
    u32 prescaler = PRESCALER[TCR.CKS];
    u64 elapsed = static_cast<u64>(scheduler->current_time()) - latch_mclk;
    u64 total_ticks = (elapsed * mclk_div) / (static_cast<u64>(mclk_mul) * prescaler);
    if (total_ticks <= flag_ticks_evaled) return;

    u32 period = FTCSR.CCLRA ? (static_cast<u32>(OCRA) + 1) : 0x10000;
    if (period == 0) period = 0x10000;
    u32 span_start = static_cast<u32>((static_cast<u64>(frc_latched) + flag_ticks_evaled) % period);
    u64 nt64 = total_ticks - flag_ticks_evaled;
    u32 nt = nt64 >= 0x10000 ? 0x10000 : static_cast<u32>(nt64);

    if (counter_passed(span_start, nt, static_cast<u32>(OCRA), period)) FTCSR.OCFA = 1;
    bool ocrb_reachable = !FTCSR.CCLRA || (static_cast<u32>(OCRB) <= static_cast<u32>(OCRA));
    if (ocrb_reachable && counter_passed(span_start, nt, static_cast<u32>(OCRB), period)) FTCSR.OCFB = 1;
    if (!FTCSR.CCLRA && (static_cast<u64>(span_start) + nt) >= 0x10000) FTCSR.OVF = 1;

    flag_ticks_evaled = total_ticks;
}

u16 FRT::read_FRC() const
{
    if (!scheduler || stopped()) return frc_latched;
    u64 elapsed_mclk = scheduler->current_time() - latch_mclk;
    u32 prescaler = PRESCALER[TCR.CKS];
    u64 ticks = (elapsed_mclk * mclk_div) / (static_cast<u64>(mclk_mul) * prescaler);
    if (FTCSR.CCLRA) {
        u32 period = static_cast<u32>(OCRA) + 1;
        if (period == 0) period = 0x10000;
        return static_cast<u16>((static_cast<u32>(frc_latched) + static_cast<u32>(ticks % period)) % period);
    }
    return static_cast<u16>((static_cast<u32>(frc_latched) + static_cast<u32>(ticks & 0xFFFF)) & 0xFFFF);
}

void FRT::schedule_next()
{
    if (stopped()) return;
    u32 prescaler = PRESCALER[TCR.CKS];
    u32 curr = static_cast<u32>(frc_latched);
    u32 period = FTCSR.CCLRA ? (static_cast<u32>(OCRA) + 1) : 0x10000;
    if (period == 0) period = 0x10000;

    auto ticks_until = [&](u32 target) -> u32 {
        target %= period;
        u32 t = (target + period - curr) % period;
        return t == 0 ? period : t;
    };

    u32 t = ticks_until(static_cast<u32>(OCRA));

    bool ocrb_reachable = !FTCSR.CCLRA || (static_cast<u32>(OCRB) <= static_cast<u32>(OCRA));
    if (ocrb_reachable) {
        u32 t2 = ticks_until(static_cast<u32>(OCRB));
        if (t2 < t) t = t2;
    }

    if (!FTCSR.CCLRA) {
        u32 tovf = ticks_until(0);
        if (tovf < t) t = tovf;
    }

    pending_ticks = t;
    u64 mclk_delta = (static_cast<u64>(t) * prescaler * mclk_mul) / mclk_div;
    next_event_at = latch_mclk + mclk_delta;
    u64 now = static_cast<u64>(scheduler->current_time());
    if (next_event_at <= now) next_event_at = now + 1;
    if (!irq_wanted()) return;
    sch_id = scheduler->only_add_abs(static_cast<i64>(next_event_at), 0, this, frt_cb, &sch_running);
}

void FRT::reschedule()
{
    if (!scheduler || stopped()) return;
    scheduler->delete_if_exist(sch_id);
    if (!irq_wanted()) return;
    const u64 now = static_cast<u64>(scheduler->current_time());
    const u64 at = next_event_at > now ? next_event_at : now + 1;
    sch_id = scheduler->only_add_abs(static_cast<i64>(at), 0, this, frt_cb, &sch_running);
}

void FRT::on_event()
{
    u32 ticks = pending_ticks;
    u32 period = FTCSR.CCLRA ? (static_cast<u32>(OCRA) + 1) : 0x10000;
    if (period == 0) period = 0x10000;

    u32 curr = static_cast<u32>(frc_latched);

    bool ocfa_fired = counter_passed(curr, ticks, static_cast<u32>(OCRA), period);
    bool ocrb_reachable = !FTCSR.CCLRA || (static_cast<u32>(OCRB) <= static_cast<u32>(OCRA));
    bool ocfb_fired = ocrb_reachable && counter_passed(curr, ticks, static_cast<u32>(OCRB), period);
    bool did_ovf = !FTCSR.CCLRA && ((static_cast<u64>(curr) + ticks) >= 0x10000);

    if (FTCSR.CCLRA && ocfa_fired) {
        frc_latched = 0;
    } else {
        frc_latched = static_cast<u16>((curr + ticks) & 0xFFFF);
    }
    latch_mclk = next_event_at;
    flag_ticks_evaled = 0;

    if (ocfa_fired && !FTCSR.OCFA) {
        FTCSR.OCFA = 1;
        if (TIER.OCIAE) cpu->interrupt_pend(IRQ_frt_ocia, 1);
    }
    if (ocfb_fired && !FTCSR.OCFB) {
        FTCSR.OCFB = 1;
        if (TIER.OCIBE) cpu->interrupt_pend(IRQ_frt_ocib, 1);
    }
    if (did_ovf && !FTCSR.OVF) {
        FTCSR.OVF = 1;
        if (TIER.OVIE) cpu->interrupt_pend(IRQ_frt_ovi, 1);
    }

    schedule_next();
}

void FRT::frt_cb(void *ptr, u64, u64, u32)
{
    static_cast<FRT *>(ptr)->on_event();
}

u64 FRT::read(u32 addr, u8 sz, bool *success)
{
    if (sz == 2) {
        bool ok1 = true, ok2 = true;
        u64 hi = read(addr, 1, &ok1);
        u64 lo = read(addr + 1, 1, &ok2);
        if (ok1 && ok2) return (hi << 8) | lo;
        *success = false;
        return 0;
    }

    switch (addr) {
        case 0xFFFFFE10: return TIER.u;
        case 0xFFFFFE11: catch_up_flags(); ftcsr_read_mask = FTCSR.u; return FTCSR.u;
        case 0xFFFFFE12: { u16 v = read_FRC(); TEMP = static_cast<u8>(v); return v >> 8; }
        case 0xFFFFFE13: return TEMP;
        case 0xFFFFFE14: { u16 v = TOCR.OCRS ? OCRB : OCRA; TEMP = static_cast<u8>(v); return v >> 8; }
        case 0xFFFFFE15: return TEMP;
        case 0xFFFFFE16: return TCR.u;
        case 0xFFFFFE17: return TOCR.u | 0xE0;
        case 0xFFFFFE18: { TEMP = static_cast<u8>(ICR); return ICR >> 8; }
        case 0xFFFFFE19: return TEMP;
        default: break;
    }
    *success = false;
    return 0;
}

void FRT::write(u32 addr, u8 sz, u64 val, bool *success)
{
    if (sz == 2) {
        bool ok1 = true, ok2 = true;
        write(addr, 1, (val >> 8) & 0xFF, &ok1);
        write(addr + 1, 1, val & 0xFF, &ok2);
        if (ok1 && ok2) return;
        *success = false;
        return;
    }

    catch_up_flags();

    u8 v = static_cast<u8>(val);
    switch (addr) {
        case 0xFFFFFE10:
            TIER.u = v | 0x01;
            if (FTCSR.OCFA && TIER.OCIAE) cpu->interrupt_pend(IRQ_frt_ocia, 1);
            if (FTCSR.OCFB && TIER.OCIBE) cpu->interrupt_pend(IRQ_frt_ocib, 1);
            if (FTCSR.OVF && TIER.OVIE) cpu->interrupt_pend(IRQ_frt_ovi, 1);
            if (FTCSR.ICF && TIER.ICIE) cpu->interrupt_pend(IRQ_frt_ici, 1);
            stop(); start();
            return;
        case 0xFFFFFE11: {
            u8 clr = static_cast<u8>(~v & FTCSR.u & ftcsr_read_mask & 0x8E);
            FTCSR.u &= ~clr;
            ftcsr_read_mask &= v;
            FTCSR.CCLRA = static_cast<u8>(v & 0x01);
            if (!FTCSR.OCFA) cpu->interrupt_pend(IRQ_frt_ocia, 0);
            if (!FTCSR.OCFB) cpu->interrupt_pend(IRQ_frt_ocib, 0);
            if (!FTCSR.OVF) cpu->interrupt_pend(IRQ_frt_ovi, 0);
            if (!FTCSR.ICF) cpu->interrupt_pend(IRQ_frt_ici, 0);
            stop(); start();
            return;
        }
        case 0xFFFFFE12: TEMP = v; return;
        case 0xFFFFFE13:
            stop();
            frc_latched = static_cast<u16>((static_cast<u16>(TEMP) << 8) | v);
            start();
            return;
        case 0xFFFFFE14: TEMP = v; return;
        case 0xFFFFFE15:
            stop();
            if (TOCR.OCRS) OCRB = static_cast<u16>((static_cast<u16>(TEMP) << 8) | v);
            else OCRA = static_cast<u16>((static_cast<u16>(TEMP) << 8) | v);
            start();
            return;
        case 0xFFFFFE16:
            stop();
            TCR.u = v & 0x83;
            start();
            return;
        case 0xFFFFFE17:
            TOCR.u = v & 0x1F;
            return;
        case 0xFFFFFE18:
        case 0xFFFFFE19:
            return;
        default: break;
    }
    *success = false;
}

}
