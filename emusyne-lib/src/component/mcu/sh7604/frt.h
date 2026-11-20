#pragma once
#include "helpers/int.h"
#include "helpers/scheduler.h"
#include "sh2.h"

namespace SH7604 {

struct FRT {
    SH7604::core *cpu{};
    scheduler_t *scheduler{};
    u32 mclk_mul{7};
    u32 mclk_div{3};

    void reset();

    [[nodiscard]] u64 read(u32 addr, u8 sz, bool *success);
    void write(u32 addr, u8 sz, u64 val, bool *success);
    void reschedule();
    void register_callbacks() {
        if (!scheduler) return;
        scheduler->register_callback(this, &frt_cb, &frt_cb, &sch_running);
        scheduler->register_cancellation_pointer(&sch_id);
    }

    union TIER_t {
        struct { u8 : 1; u8 OVIE : 1; u8 OCIBE : 1; u8 OCIAE : 1; u8 : 3; u8 ICIE : 1; };
        u8 u{};
    } TIER{};

    union FTCSR_t {
        struct { u8 CCLRA : 1; u8 OVF : 1; u8 OCFB : 1; u8 OCFA : 1; u8 : 3; u8 ICF : 1; };
        u8 u{};
    } FTCSR{};

    u16 OCRA{0xFFFF};
    u16 OCRB{0xFFFF};

    union TCR_t {
        struct { u8 CKS : 2; u8 : 5; u8 IEDG : 1; };
        u8 u{};
    } TCR{};

    union TOCR_t {
        struct { u8 OLVLB : 1; u8 OLVLA : 1; u8 : 2; u8 OCRS : 1; u8 : 3; };
        u8 u{};
    } TOCR{};

    u16 ICR{};

    u64 next_event_at{};
    u64 sch_id{};
    bool sch_running{};

private:
    u16 frc_latched{};
    u64 latch_mclk{};
    u64 flag_ticks_evaled{};
    u32 pending_ticks{};
    u8 TEMP{};
    u8 ftcsr_read_mask{};

    static constexpr u32 PRESCALER[4] = {8, 32, 128, 0};
    [[nodiscard]] bool stopped() const { return PRESCALER[TCR.CKS] == 0; }
    [[nodiscard]] bool irq_wanted() const { return TIER.OCIAE || TIER.OCIBE || TIER.OVIE; }

    [[nodiscard]] u16 read_FRC() const;
    void catch_up_flags();
    void stop();
    void start();
    void schedule_next();
    void on_event();

    static void frt_cb(void *ptr, u64 key, u64 clock, u32 jitter);

    [[nodiscard]] static bool counter_passed(u32 start, u32 count, u32 target, u32 period)
    {
        if (count == 0) return false;
        if (count >= period) return true;
        target %= period;
        u32 end = (start + count) % period;
        if (end > start) return target > start && target <= end;
        return target > start || target <= end;
    }
};

}
