#pragma once
#include "helpers/int.h"
#include "helpers/scheduler.h"
#include "sh2.h"

namespace SH7604 {

struct WDT {
    SH7604::core *cpu{};
    scheduler_t *scheduler{};
    u32 mclk_mul{7}, mclk_div{3};

    void reset();

    [[nodiscard]] u64 read(u32 addr, u8 sz, bool *success);
    void write(u32 addr, u8 sz, u64 val, bool *success);
    void reschedule();
    void register_callbacks() {
        if (!scheduler) return;
        scheduler->register_callback(this, &wdt_cb, &wdt_cb, &sch_running);
        scheduler->register_cancellation_pointer(&sch_id);
    }

    union WTCSR_t {
        struct { u8 CKS : 3; u8 : 2; u8 TME : 1; u8 WT_nIT : 1; u8 OVF : 1; };
        u8 u{};
    } WTCSR{};
    u8 WTCNT{};
    union RSTCSR_t {
        struct { u8 : 5; u8 RSTS : 1; u8 RSTE : 1; u8 WOVF : 1; };
        u8 u{};
    } RSTCSR{};

    u64 next_event_at{};
    u64 sch_id{};
    bool sch_running{};

private:
    u64 latch_mclk{};
    bool ovf_read{};
    static constexpr u32 SHIFT[8] = {1, 6, 7, 8, 9, 10, 12, 13};

    [[nodiscard]] u64 now_mclk() const { return scheduler ? static_cast<u64>(scheduler->current_time()) : 0; }
    [[nodiscard]] u8 read_WTCNT() const;
    void relatch();
    void on_event();
    static void wdt_cb(void *ptr, u64 key, u64 clock, u32 jitter);
};

}
