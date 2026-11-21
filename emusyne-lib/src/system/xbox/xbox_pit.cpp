#include "xbox_bus.h"
#include <algorithm>
#include <cstdlib>
#include <limits>

namespace XBOX {
u64 core::pit_deadline() const {
    const u32 clocks = pit.ch[0].next_transition();
    if (clocks == PIT8254::CHANNEL::never) return std::numeric_limits<i64>::max();
    return static_cast<u64>((static_cast<unsigned __int128>(pit_observed[0] + clocks) * timing_hz + pit_hz - 1) / pit_hz);
}

void core::pit_schedule() {
    const u64 due = pit_deadline();
    schedule_deadline(due);
    cpu.refresh_scheduler_deadline();
}

void core::advance_pit(u64 now) {
    const u64 clocks = static_cast<u64>(static_cast<unsigned __int128>(now) * pit_hz / timing_hz);
    for (u8 n = 0; n < 3; ++n) {
        if (clocks < pit_observed[n]) continue;
        const u64 edges = pit.ch[n].tick(clocks - pit_observed[n]);
        pit_observed[n] = clocks;
        if (!n) {
            if (edges) { set_irq(0, false); set_irq(0, true); }
            set_irq(0, pit.ch[0].out && pit.ch[0].configured);
        }
    }
}

bool core::pit_read(u16 port, u8 width, u32 &value) {
    if (width != 1 || port == 0x43) return false; // control port is not a readable register
    advance_pit(now());
    if (!pit.ch[port & 3].configured) return false; // power-on count is undefined
    value = pit.read(port & 3); pit_schedule(); return true;
}

bool core::pit_write(u16 port, u8 width, u8 value) {
    if (width != 1) return false;
    const u8 selected = port & 3;
    if (selected == 1 || selected == 2) return false;
    if (selected == 3 && (value >> 6) != 3 && (value >> 6) != 0 && (value & 0x30)) return false;
    if (selected == 3 && (value >> 6) == 3 && (value & 1)) return false;
    if (selected == 0) {
        const auto &c = pit.ch[0]; if (!c.configured) return false;
        if (c.access != 3 || c.write_high) {
            const u16 reload = c.access == 1 ? value : c.access == 2 ? static_cast<u16>(value) << 8 : static_cast<u16>(value) << 8 | c.write_low;
            if ((c.mode == 2 || c.mode == 3) && reload == 1) return false;
            if (c.bcd()) for (u8 shift = 0; shift < 16; shift += 4) if (((reload >> shift) & 15) > 9) return false;
        }
    }
    advance_pit(now());
    pit.write(selected, value);
    set_irq(0, pit.ch[0].out && pit.ch[0].configured);
    pit_schedule(); return true;
}
}
