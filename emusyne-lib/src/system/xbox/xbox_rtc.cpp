#include "xbox_bus.h"
#include <algorithm>
#include <limits>

namespace XBOX {
namespace {
// Number of 32768 Hz oscillator ticks per selected periodic interrupt.
u32 period(u8 control) {
    const u8 rate = control & 15;
    return !rate ? 0 : rate == 1 ? 128 : rate == 2              ? 256 : 1u << (rate - 1);
}

bool running(const MC146818::core &rtc) { return (rtc.ram[10] & 0x70) == 0x20; }
}

u64 core::rtc_deadline() const {
    constexpr u64 never = std::numeric_limits<i64>::max();
    if (!running(rtc)) return never;
    u64 oscillator_due = (rtc.ram[11] & 0x80) ? never : rtc_clock.update_due;
    const u32 step = period(rtc.ram[10]);
    // Disabled PF still accumulates.
    if (step && (rtc.ram[11] & 0x40) && !(rtc.ram[12] & 0x40))
        oscillator_due = std::min(oscillator_due, (rtc_clock.observed / step + 1) * step);
    if (oscillator_due == never) return never;
    const auto cycles = (static_cast<unsigned __int128>(oscillator_due) * timing_hz + 32767) / 32768;
    return static_cast<u64>(std::min(static_cast<unsigned __int128>(never), cycles + rtc_clock.epoch));
}

void core::rtc_schedule() {
    const u64 due = rtc_deadline();
    schedule_deadline(due);
    cpu.refresh_scheduler_deadline();
}

void core::advance_rtc(u64 now) {
    if (!running(rtc)) { rtc.uip = false; return; }
    if (now < rtc_clock.epoch) return;
    const u64 ticks = static_cast<u64>(static_cast<unsigned __int128>(now - rtc_clock.epoch) * 32768 / timing_hz);
    if (ticks < rtc_clock.observed) return;
    const u32 step = period(rtc.ram[10]);
    if (step && ticks / step > rtc_clock.observed / step) rtc.periodic_tick();
    while (ticks >= rtc_clock.update_due) {
        rtc.tick_second(); rtc_clock.update_due += 32768;
    }
    rtc_clock.observed = ticks;
    // Atomic calendar transfer preceded by eight oscillator clocks of warning.
    rtc.uip = !(rtc.ram[11] & 0x80) && ticks + 8 >= rtc_clock.update_due;
    set_irq(8, rtc.irq_active());
}

bool core::rtc_read(u16 port, u8 width, u32 &value) {
    if (width != 1 || (port != 0x71 && port != 0x73)) return false;
    advance_rtc(now());
    value = rtc.read(1);
    set_irq(8, rtc.irq_active()); rtc_schedule();
    return true;
}

bool core::rtc_write(u16 port, u8 width, u8 value) {
    if (width != 1) return false;
    // DSE's historical US rules and square-wave board routing are not modeled.
    // Reject them instead of retaining an enable with no implemented effect.
    if ((port & 1) && rtc.index == 11 && (value & 9)) return false;
    if ((port & 1) && rtc.index == 10) {
        const u8 divider = value & 0x70;
        if (divider != 0x20 && divider != 0x60 && divider != 0x70 && divider != 0) return false;
    }
    const u64 now = this->now();
    advance_rtc(now);
    const bool was_running = running(rtc);
    const u8 index = rtc.index;
    // 72h takes all eight index bits, and 71h (or 73h) then reaches any of the 256 bytes: the
    // kernel writes and checks its clock-valid pattern over 10h-6Fh and 80h-FFh this way. Only
    // 70h's bit 7 masks NMI.
    if (port == 0x72) rtc.select(value);
    else rtc.write(port & 1, value);
    if (port == 0x70) rtc_clock.nmi_disabled = value & 0x80;
    if ((port & 1) && index == 10 && was_running != running(rtc)) {
        rtc_clock.epoch = now; rtc_clock.observed = 0;
        rtc_clock.update_due = 16384; // divider release: first update at 500 ms
    }
    advance_rtc(now); set_irq(8, rtc.irq_active()); rtc_schedule();
    return true;
}
}
