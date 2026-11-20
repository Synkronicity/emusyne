#pragma once
#include "helpers/int.h"
#include "helpers/scheduler.h"
#include "sh2.h"

namespace SH7604 {

struct BSC {
    SH7604::core *cpu{};
    scheduler_t *scheduler{};
    u32 mclk_mul{7}, mclk_div{3};

    bool is_master{true};

    void reset();

    [[nodiscard]] u64 read(u32 addr, u8 sz, bool *success);
    void write(u32 addr, u8 sz, u64 val, bool *success);
    void reschedule();
    void register_callbacks() {
        if (!scheduler) return;
        scheduler->register_callback(this, &ref_cb, &ref_cb, &sch_running);
        scheduler->register_cancellation_pointer(&sch_id);
    }

    u16 BCR1{0x03F0};
    u16 BCR2{0x00FC};
    u16 WCR{0xAAFF};
    u16 MCR{};
    union RTCSR_t {
        struct { u16 : 3; u16 CKS : 3; u16 CMIE : 1; u16 CMF : 1; u16 : 8; };
        u16 u{};
    } RTCSR{};
    u8 RTCNT{};
    u8 RTCOR{};

    u64 next_event_at{};
    u64 sch_id{};
    bool sch_running{};

private:
    u64 latch_mclk{};
    static constexpr u32 REF_SHIFT[8] = {0, 2, 4, 6, 8, 10, 11, 12};

    [[nodiscard]] u64 now_mclk() const { return scheduler ? static_cast<u64>(scheduler->current_time()) : 0; }
    [[nodiscard]] u8 read_RTCNT() const;
    void relatch();
    void on_event();
    static void ref_cb(void *ptr, u64 key, u64 clock, u32 jitter);
};

}
