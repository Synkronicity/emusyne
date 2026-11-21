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

u64 RTC::deadline() const {
    constexpr u64 never = std::numeric_limits<i64>::max();
    if (!running(chip)) return never;
    u64 oscillator_due = (chip.ram[11] & 0x80) ? never : clock.update_due;
    const u32 step = period(chip.ram[10]);
    // Disabled PF still accumulates.
    if (step && (chip.ram[11] & 0x40) && !(chip.ram[12] & 0x40))
        oscillator_due = std::min(oscillator_due, (clock.observed / step + 1) * step);
    if (oscillator_due == never) return never;
    const auto cycles = (static_cast<unsigned __int128>(oscillator_due) * core::timing_hz + 32767) / 32768;
    return static_cast<u64>(std::min(static_cast<unsigned __int128>(never), cycles + clock.epoch));
}

void RTC::schedule() {
    const u64 due = deadline();
    bus->schedule_deadline(due);
    bus->cpu.refresh_scheduler_deadline();
}

void RTC::advance(u64 now) {
    if (!running(chip)) { chip.uip = false; return; }
    if (now < clock.epoch) return;
    const u64 ticks = static_cast<u64>(static_cast<unsigned __int128>(now - clock.epoch) * 32768 / core::timing_hz);
    if (ticks < clock.observed) return;
    const u32 step = period(chip.ram[10]);
    if (step && ticks / step > clock.observed / step) chip.periodic_tick();
    while (ticks >= clock.update_due) {
        chip.tick_second(); clock.update_due += 32768;
    }
    clock.observed = ticks;
    // Atomic calendar transfer preceded by eight oscillator clocks of warning.
    chip.uip = !(chip.ram[11] & 0x80) && ticks + 8 >= clock.update_due;
    bus->lpc.set_irq(8, chip.irq_active());
}

bool RTC::read(u16 port, u8 width, u32 &value) {
    if (width != 1 || (port != 0x71 && port != 0x73)) return false;
    advance(bus->now());
    value = chip.read(1);
    bus->lpc.set_irq(8, chip.irq_active()); schedule();
    return true;
}

bool RTC::write(u16 port, u8 width, u8 value) {
    if (width != 1) return false;
    // DSE's historical US rules and square-wave board routing are not modeled.
    // Reject them instead of retaining an enable with no implemented effect.
    if ((port & 1) && chip.index == 11 && (value & 9)) return false;
    if ((port & 1) && chip.index == 10) {
        const u8 divider = value & 0x70;
        if (divider != 0x20 && divider != 0x60 && divider != 0x70 && divider != 0) return false;
    }
    const u64 now = bus->now();
    advance(now);
    const bool was_running = running(chip);
    const u8 index = chip.index;
    // 72h takes all eight index bits, and 71h (or 73h) then reaches any of the 256 bytes: the
    // kernel writes and checks its clock-valid pattern over 10h-6Fh and 80h-FFh this way. Only
    // 70h's bit 7 masks NMI.
    if (port == 0x72) chip.select(value);
    else chip.write(port & 1, value);
    if (port == 0x70) clock.nmi_disabled = value & 0x80;
    if ((port & 1) && index == 10 && was_running != running(chip)) {
        clock.epoch = now; clock.observed = 0;
        clock.update_due = 16384; // divider release: first update at 500 ms
    }
    advance(now); bus->lpc.set_irq(8, chip.irq_active()); schedule();
    return true;
}

void RTC::reset() {
    chip.reset_control();
    chip.uip = false;
    clock = {};
}
}
