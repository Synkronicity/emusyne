#pragma once

#include "helpers/physical_io.h"
#include "helpers/scheduler.h"
#include "helpers/sram.h"

#include "ps1_sio.h"

namespace PS1::SIO {

struct memcard {
    static constexpr u32 scheduler_ack_callback = 1;

    // PIO pointer
    explicit memcard(PS1::core *parent = nullptr);
    void attach(PS1::core *parent);
    void detach();
    void reset_protocol();
    template<bool do_debug> void schedule_ack(u64 clock_cycle, u64 time, u32 level);
    u8 exchange_byte(u8 byte, u64 clock_cycle);;
    physical_io_device *pio{};

    u8 do_read(u8 byte);
    u8 do_write(u8 byte);

    core *bus{};
    bool do_ack{};

    struct {
        u32 addr{};
        u8 last_byte{};
        u8 CKSUM{};
    } io{};

    device interface{};
    u8 FLAG{8};

    u32 protocol_step{};
    u32 selected{};
    u32 cmd{};
    u8 buttons[2]{};
    u64 scheduler_device_id{};
    u64 sch_id{};
    bool still_sched{};
};

void initialize_memcard_pio(physical_io_device &pio, u32 num, const char *name);

}
