#include "xbox_bus.h"
#include "helpers/scaled.h"
#include <algorithm>
#include <limits>

namespace XBOX {
namespace {
constexpr u64 never = std::numeric_limits<i64>::max();
constexpr u64 half_period = u64{1} << 31; // kernel extends the 32-bit counter's MSB
bool within(u8 offset, u8 width, u8 base) {
    return (width == 1 || width == 2 || width == 4) && offset >= base && static_cast<u32>(offset) + width <= static_cast<u32>(base) + 4;
}

u32 lane_mask(u8 width) { return width == 4 ? UINT32_MAX : (1u << (width * 8)) - 1; }
}

void ACPI::update_interrupt() {
    const u16 fixed = pm_fixed.status & pm_fixed.enable;
    const u16 selected = (pm_gpe.status & pm_gpe.enable) | (fixed & 0x0700);
    // AMD-family timer/global events always select SCI. Other fixed/GP events select SCI or
    // legacy SMI using PM04.
    bus->lpc.set_device_irq(irq_source::sci, (fixed & 0x21) || (selected && (pm1_control & 1)));
    if (selected && !(pm1_control & 1))
        bus->fail(access_kind::pm_event, (bus->lpc_bar & 0xffffff00) + 0x20, selected, 2);
}

void ACPI::latch_event(u16 events) {
    pm_gpe.status |= events;
    update_interrupt();
}

void ACPI::latch_fixed_event(u16 events) {
    pm_fixed.status |= events & 0x8f31;
    update_interrupt();
}

void ACPI::advance(u64 now) {
    static_assert(pm_timer_hz * ticks_per == core::timing_hz * counts_per);
    const u64 ticks = scaled(now, counts_per, 0, ticks_per).quotient;
    if (ticks < pm_timer_observed) return;
    const bool crossed = ticks / half_period != pm_timer_observed / half_period;
    pm_timer_observed = ticks;
    if (crossed) latch_fixed_event(1);
}

u64 ACPI::deadline() const {
    if (!(pm_fixed.enable & 1) || (pm_fixed.status & 1)) return never;
    const u64 boundary = (pm_timer_observed / half_period + 1) * half_period;
    return std::min<u64>(never, scaled(boundary, ticks_per, counts_per - 1, counts_per).quotient);
}

void ACPI::schedule() {
    const u64 due = deadline();
    bus->schedule_deadline(due);
    bus->cpu.refresh_scheduler_deadline();
}

bool ACPI::read_fixed_hardware(u8 offset, u8 width, u32 &value) {
    if (within(offset, width, 0) || within(offset, width, 0x20)) {
        advance(bus->now());
        const auto &bank = offset < 4 ? pm_fixed : pm_gpe;
        const u32 packed = bank.status | (static_cast<u32>(bank.enable) << 16);
        value = (packed >> ((offset & 3) * 8)) & lane_mask(width);
        return true;
    }
    if ((offset == 4 && (width == 1 || width == 2)) || (offset == 5 && width == 1)) {
        value = (pm1_control >> ((offset - 4) * 8)) & lane_mask(width);
        return true;
    }
    if ((offset == 0x28 && (width == 1 || width == 2)) || (offset == 0x29 && width == 1)) {
        advance(bus->now());
        // AMD-family PM28 inference: fixed-event summary is combinatorial; these GP status
        // fields alias PM20 even while masked. MCPX's SMC event at PM20 bit1 is not the TCO
        // summary at PM28 bit1.
        const u16 status = (pm_gpe.status & 0x4720) |
                         ((pm_fixed.status & pm_fixed.enable) ? 4 : 0) |
                         (bus->smbus.irq_pending() ? 0x0800 : 0);
        value = (status >> ((offset - 0x28) * 8)) & lane_mask(width);
        return true;
    }
    if (within(offset, width, 8)) {
        advance(bus->now());
        value = (static_cast<u32>(pm_timer_observed) >> ((offset - 8) * 8)) & lane_mask(width);
        return true;
    }
    return false;
}

bool ACPI::write_fixed_hardware(u8 offset, u8 width, u32 value) {
    if (within(offset, width, 0) || within(offset, width, 0x20)) {
        const u32 shift = (offset & 3) * 8;
        const u32 mask = lane_mask(width) << shift, bits = (value << shift) & mask;
        auto &bank = offset < 4 ? pm_fixed : pm_gpe;
        const u16 enable = (bank.enable & ~(mask >> 16)) | (bits >> 16);
        if (offset < 4 && (enable & ~0x0721)) return false;
        advance(bus->now());
        bank.status &= ~bits;
        bank.enable = enable;
        update_interrupt();
        schedule();
        return true;
    }
    if ((offset == 4 && (width == 1 || width == 2)) || (offset == 5 && width == 1)) {
        const u32 shift = (offset - 4) * 8, mask = lane_mask(width) << shift;
        const u32 next = (pm1_control & ~mask) | ((value << shift) & mask);
        if (next & ~0x1c03u) return false;
        advance(bus->now());
        pm1_control = next;
        update_interrupt();
        schedule();
        return true;
    }
    if ((offset == 0x28 && (width == 1 || width == 2)) || (offset == 0x29 && width == 1)) {
        advance(bus->now());
        const u16 bits = (value & lane_mask(width)) << ((offset - 0x28) * 8);
        // Summary and reserved bits ignore writes. Clearing an alias updates the single
        // underlying latch.
        pm_gpe.status &= ~(bits & 0x4720);
        update_interrupt();
        schedule();
        return true;
    }
    // PM08 is read-only. Writes have no reset/phase side effect.
    return within(offset, width, 8);
}

bool ACPI::read(u8 offset, u8 width, u32 &value) {
    if (offset < 0x24 || (offset >= 0x28 && offset < 0x2a)) return read_fixed_hardware(offset, width, value);
    if ((offset == 0x26 && (width == 1 || width == 2)) || (offset == 0x27 && width == 1)) {
        value = (resume_enable >> ((offset - 0x26) * 8)) & (width == 1 ? 0xff : 0xffff);
        return true;
    }
    if (offset >= 0xc0 && offset <= 0xd9 && width == 1) {
        const u8 pin = offset - 0xc0;
        if (pin == 0 && !gpio[0].input_known) {
            // The TV encoder's field pin: which of the picture's two fields is on, as the encoder's own count of them has it
            // (SMBUS's encoder_field). D3D's vertical blank handler shows a picture of presentation interval two only
            // where this says the even one, and reads it more than once a blank.
            const bool field = bus->gpu.vblank_count() & 1;
            value = gpio[0].control | (field ? 0x20 : 0) | (gpio[0].latched ? 0x40 : 0);
            return true;
        }
        bool high;
        if (!gpio_level(pin, high)) return false;
        value = gpio[pin].control | (high ? 0x20 : 0) | (gpio[pin].latched ? 0x40 : 0);
        return true;
    }
    if ((offset == 0x48 && (width == 1 || width == 2)) || (offset == 0x49 && width == 1)) {
        value = (tco_control >> ((offset - 0x48) * 8)) & (width == 1 ? 0xff : 0xffff);
        return true;
    }
    return false;
}

bool ACPI::write(u8 offset, u8 width, u32 value) {
    if (offset < 0x24 || (offset >= 0x28 && offset < 0x2a)) return write_fixed_hardware(offset, width, value);
    if ((offset == 0x26 && (width == 1 || width == 2)) || (offset == 0x27 && width == 1)) {
        const u32 shift = (offset - 0x26) * 8;
        const u32 mask = (width == 1 ? 0xffu : 0xffffu) << shift;
        const u32 next = (resume_enable & ~mask) | ((value << shift) & mask);
        if (next & ~0x7f0fu) return false;
        // Wake configuration has no effect in S0.
        resume_enable = next;
        return true;
    }
    if (offset >= 0xc0 && offset <= 0xd9 && width == 1) {
        const u8 byte = value;
        const u8 control = byte & 0x1f;
        // Common AMD-family GPIO encoding inferred for MCPX.
        // An alternate mux releases the GPIO driver.
        if ((byte & 0x90) || control == 6 || control == 7) return false;
        const u8 pin = offset - 0xc0;
        gpio[pin].control = control;
        update_gpio(pin);
        if (byte & 0x40) gpio[pin].latched = false;
        return true;
    }
    if ((offset != 0x48 || (width != 1 && width != 2)) && (offset != 0x49 || width != 1)) return false;
    const u32 shift = (offset - 0x48) * 8;
    const u32 mask = (width == 1 ? 0xffu : 0xffffu) << shift;
    const u32 next = (tco_control & ~mask) | ((value << shift) & mask);
    // Inferred MCPX compatibility with AMD-766 PM48 TCOHALT (bit 11).
    if (next != 0x0800) return false;
    tco_control = next;
    return true;
}

i32 ACPI::gpio_output(u8 pin) const {
    return pin < gpio.size() && (gpio[pin].control & 0x0c) == 4 ? gpio[pin].control & 1 : -1;
}

u8 ACPI::gpio_control(u8 pin) const {
    return pin < gpio.size() ? gpio[pin].control : 0xff;
}

bool ACPI::gpio_level(u8 pin, bool &high) const {
    if (pin >= gpio.size()) return false;
    // Alternate functions can drive the pad themselves.
    if (gpio[pin].control & 8) return false;
    const i32 drive = gpio_output(pin);
    if (drive >= 0) {
        high = drive;
        return true;
    }
    if (!gpio[pin].input_known) return false;
    high = gpio[pin].input;
    return true;
}

void ACPI::update_gpio(u8 pin) {
    bool high;
    if (!gpio_level(pin, high)) return;
    auto &p = gpio[pin];
    const bool active = high == static_cast<bool>(p.control & 1);
    if (active && !p.active) p.latched = true;
    p.active = active;
}

void ACPI::set_gpio_input(u8 pin, bool high) {
    if (pin >= gpio.size()) return;
    gpio[pin].input_known = true;
    gpio[pin].input = high;
    update_gpio(pin);
}

bool ACPI::gpio_input_active(u8 pin, bool &active) const {
    bool high;
    if (!gpio_level(pin, high)) return false;
    active = (gpio[pin].control & 2) ? gpio[pin].latched : high == static_cast<bool>(gpio[pin].control & 1);
    return true;
}

void ACPI::reset() {
    tco_control = 0;
    pm_fixed = {};
    pm_gpe = {};
    pm_timer_observed = 0;
    pm1_control = 0;
    resume_enable = 0x2200;
    gpio = {};
}
}
