#pragma once

#include "helpers/physical_io.h"
#include "helpers/scheduler.h"

#include "ps1_sio.h"

namespace PS1::SIO {

struct digital_gamepad {
    static constexpr u32 scheduler_ack_callback = 1;

    // PIO pointer
    explicit digital_gamepad(PS1::core *parent = nullptr);
    bool attach(PS1::core *parent);
    void detach();
    void reset_protocol();
    void latch_buttons();
    void set_dualshock(bool on);
    template<bool do_debug> void schedule_ack(u64 clock_cycle, u64 time, u32 level);
    u8 exchange_byte(u8 byte, u64 clock_cycle); ;
    physical_io_device *pio{};
    std::vector<HID_digital_button *> button_inputs{};

    core *bus{};

    device interface{};

    u32 protocol_step{};
    u32 selected{};
    u32 cmd{};
    u32 sio_port{1};
    u8 buttons[2]{};
    bool analog{};
    u8 analog_vals[4]{}; // right X, right Y, left X, left Y (0x80 = centre)
    u64 scheduler_device_id{};
    u64 sch_id{};
    bool still_sched{};
};

void initialize_gamepad_pio(physical_io_device &pio, u32 num, const char *name);

}
