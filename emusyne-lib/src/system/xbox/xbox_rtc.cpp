#include "xbox_bus.h"
#include "helpers/scaled.h"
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

// The 32768 Hz oscillator's ticks in as many board ticks.
constexpr u64 oscillator_per = 64, ticks_per = 1'953'125;
static_assert(32768 * ticks_per == core::timing_hz * oscillator_per);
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
    return std::min(never, scaled(oscillator_due, ticks_per, oscillator_per - 1, oscillator_per).quotient + clock.epoch);
}

void RTC::schedule() {
    const u64 due = deadline();
    bus->schedule_deadline(due);
    bus->cpu.refresh_scheduler_deadline();
}

void RTC::advance(u64 now) {
    if (!running(chip)) {
        chip.uip = false;
        return;
    }
    if (now < clock.epoch) return;
    const u64 ticks = scaled(now - clock.epoch, oscillator_per, 0, ticks_per).quotient;
    if (ticks < clock.observed) return;
    const u32 step = period(chip.ram[10]);
    if (step && ticks / step > clock.observed / step) chip.periodic_tick();
    while (ticks >= clock.update_due) {
        chip.tick_second();
        clock.update_due += 32768;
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
    bus->lpc.set_irq(8, chip.irq_active());
    schedule();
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
        clock.epoch = now;
        clock.observed = 0;
        clock.update_due = 16384; // divider release: first update at 500 ms
    }
    advance(now);
    bus->lpc.set_irq(8, chip.irq_active());
    schedule();
    return true;
}

void RTC::reset() {
    chip.reset_control();
    chip.uip = false;
    clock = {};
}

namespace {
i64 days_from_civil(i64 year, u32 month, u32 day) {
    year -= month <= 2;
    const i64 era = (year >= 0 ? year : year - 399) / 400;
    const i64 month_number = month;
    const i64 year_of_era = year - era * 400;
    const i64 day_of_year = (153 * (month_number > 2 ? month_number - 3 : month_number + 9) + 2) / 5 + day - 1;
    return era * 146097 + year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year - 719468;
}

rtc_datetime civil_from_seconds(i64 seconds) {
    const i64 days = (seconds >= 0 ? seconds : seconds - 86399) / 86400;
    const i64 of_day = seconds - days * 86400;
    const i64 days_from_march_0000 = days + 719468;
    const i64 era = (days_from_march_0000 >= 0 ? days_from_march_0000 : days_from_march_0000 - 146096) / 146097;
    const i64 day_of_era = days_from_march_0000 - era * 146097;
    const i64 year_of_era = (day_of_era - day_of_era / 1460 + day_of_era / 36524 - day_of_era / 146096) / 365;
    const i64 day_of_year = day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
    const i64 month_from_march = (5 * day_of_year + 2) / 153;
    const i64 month = month_from_march < 10 ? month_from_march + 3 : month_from_march - 9;
    rtc_datetime out{};
    out.year = static_cast<u16>(year_of_era + era * 400 + (month <= 2));
    out.month = static_cast<u8>(month);
    out.day = static_cast<u8>(day_of_year - (153 * month_from_march + 2) / 5 + 1);
    out.hour = static_cast<u8>(of_day / 3600);
    out.minute = static_cast<u8>(of_day / 60 % 60);
    out.second = static_cast<u8>(of_day % 60);
    out.weekday = static_cast<u8>(((days % 7) + 11) % 7); // 1970-01-01 was a Thursday (4)
    return out;
}

i64 seconds_from_civil(const rtc_datetime &t) {
    return days_from_civil(t.year, t.month, t.day) * 86400 + t.hour * 3600 + t.minute * 60 + t.second;
}
}

i64 RTC::utc() const {
    // The kernel keeps 2000-2099 in the two-digit year.
    rtc_datetime t{};
    t.year = static_cast<u16>(2000 + chip.decode(chip.ram[9]));
    t.month = chip.decode(chip.ram[8]);
    t.day = chip.decode(chip.ram[7]);
    t.hour = chip.hour();
    t.minute = chip.decode(chip.ram[2]);
    t.second = chip.decode(chip.ram[0]);
    if (t.month < 1 || t.month > 12 || t.day < 1 || t.day > 31 || t.hour > 23 || t.minute > 59 || t.second > 59) return -1;
    return seconds_from_civil(t);
}

void RTC::set_utc(i64 seconds) {
    const rtc_datetime t = civil_from_seconds(seconds);
    if (t.year < 2000 || t.year > 2099) return;
    chip.ram[0] = chip.encode(t.second);
    chip.ram[2] = chip.encode(t.minute);
    chip.set_hour(t.hour);
    chip.ram[6] = chip.encode(t.weekday); // 0 is Sunday: what the kernel itself writes
    chip.ram[7] = chip.encode(t.day);
    chip.ram[8] = chip.encode(t.month);
    chip.ram[9] = chip.encode(t.year % 100);
    // The century in 7Fh, where the kernel reads it with the year and writes it when it sets the clock.
    chip.ram[0x7f] = chip.encode(t.year / 100);
}

void core::sync_rtc_pio() {
    JSM_RTC &pio = pios.rtc.rtc;
    if (pio.reseed) {
        const rtc_datetime &source = pio.source == RTC_SOURCE_USER ? pio.user : pio.wall;
        if (pio.source == RTC_SOURCE_USER || pio.wall_valid) rtc.set_utc(seconds_from_civil(source) - pio.utc_offset);
        pio.reseed = false;
    }
    const i64 utc = rtc.utc();
    if (utc >= 0) pio.game = civil_from_seconds(utc + pio.utc_offset);
}

bool core::get_current_rtc_epoch(i64 &epoch_out) {
    epoch_out = rtc.utc();
    return epoch_out >= 0;
}

bool core::set_current_rtc_epoch(i64 epoch) {
    if (epoch < 0) return false;
    rtc.set_utc(epoch);
    JSM_RTC &pio = pios.rtc.rtc;
    pio.user = civil_from_seconds(epoch + pio.utc_offset);
    pio.source = RTC_SOURCE_USER;
    pio.reseed = false;
    sync_rtc_pio();
    return rtc.utc() == epoch;
}
}
