#include "ptimer.h"
#include "helpers/scaled.h"
#include <limits>

namespace NVxx {
namespace { constexpr u64 period = 1ull << 27, counter_mask = (1ull << 56) - 1; }
void timer::compare_again() {
    remaining = ((alarm >> 5) - (counter & (period - 1))) & (period - 1);
}

void timer::advance(u64 now, u64 source_hz, u64 host_hz) {
    if (now < observed) return;
    const u64 elapsed = now - observed;
    observed = now;
    if (!running() || !source_hz) return;
    const u64 denominator = host_hz * divisor;
    const auto [ticks, rest] = scaled(elapsed, source_hz * multiplier, fraction, denominator);
    fraction = rest;
    counter = (counter + ticks) & counter_mask;
    if (alarm_written) {
        if (ticks >= remaining) {
            pending = 1;
            remaining = period - (ticks - remaining) % period;
        } else remaining -= ticks;
    }
}

u64 timer::deadline(u64 source_hz, u64 host_hz) const {
    constexpr u64 never = std::numeric_limits<i64>::max();
    if (!alarm_written || pending || !running() || !source_hz) return never;
    if (!remaining) return observed;
    const u64 rate = source_hz * multiplier, unit = host_hz * divisor;
    const unsigned __int128 due = observed + scaled(remaining - 1, unit, unit - fraction + rate - 1, rate).quotient;
    return due < never ? static_cast<u64>(due) : never;
}

bool timer::read(u32 offset, u32 &value) const {
    switch (offset) {
        case 0x100: value = pending; return true;
        case 0x140: value = enable; return true;
        case 0x200: if (!divisor) return false; value = divisor; return true;
        case 0x210: value = multiplier; return true;
        case 0x400: if (!divisor) return false; value = static_cast<u32>(counter << 5); return true;
        case 0x410: if (!divisor) return false; value = static_cast<u32>(counter >> 27); return true;
        case 0x420: value = alarm; return true;
        default: return false;
    }
}

bool timer::write(u32 offset, u32 value) {
    switch (offset) {
        case 0x100: pending &= ~(value & 1); return true;
        case 0x140: enable = value & 1; return true;
        case 0x200:
            if (!static_cast<u16>(value) || multiplier > static_cast<u16>(value)) return false;
            divisor = static_cast<u16>(value);
            fraction = 0;
            return true;
        case 0x210:
            if (static_cast<u16>(value) > divisor) return false;
            multiplier = static_cast<u16>(value);
            fraction = 0;
            return true;
        case 0x400: counter = (counter & ~(period - 1)) | (value >> 5); fraction = 0; compare_again(); return true;
        case 0x410: counter = (counter & (period - 1)) | (static_cast<u64>(value & 0x1fffffff) << 27); fraction = 0; compare_again(); return true;
        case 0x420: alarm = value & 0xffffffe0; alarm_written = true; compare_again(); return true;
        default: return false;
    }
}
}
