#pragma once
#include <array>
#include "helpers/int.h"

namespace XBOX {
struct core;

struct ACPI {
    explicit ACPI(core *parent) : bus(parent) {}
    bool read(u8 offset, u8 width, u32 &value);
    bool write(u8 offset, u8 width, u32 value);
    void latch_event(u16 events);
    void latch_fixed_event(u16 events);
    void advance(u64 now);
    u64 deadline() const;
    void set_gpio_input(u8 pin, bool high);
    bool gpio_input_active(u8 pin, bool &active) const;
    i32 gpio_output(u8 pin) const;
    u8 gpio_control(u8 pin) const;
    void reset();
    void update_interrupt();
    void schedule();
    bool read_fixed_hardware(u8 offset, u8 width, u32 &value);
    bool write_fixed_hardware(u8 offset, u8 width, u32 value);
    bool gpio_level(u8 pin, bool &high) const;
    void update_gpio(u8 pin);

    static constexpr u64 pm_timer_hz = 3'375'000;
    // Its counts in as many board ticks.
    static constexpr u64 counts_per = 27, ticks_per = 8'000;
    core *bus;
    u16 tco_control{};
    struct pm_events { u16 status{}, enable{}; } pm_fixed, pm_gpe; // PM20 W1C / PM22 enable
    u64 pm_timer_observed{};
    u16 pm1_control{}; // PM04: SCI mode, bus-master reload, sleep selection
    u16 resume_enable{0x2200};
    struct gpio_pin {
        u8 control{};
        bool input_known{}, input{}, active{}, latched{};
    };
    std::array<gpio_pin, 26> gpio{};
    // GPIO0: the TV-encoder field pin (bit5).
    bool gpio_field{};
};
}
