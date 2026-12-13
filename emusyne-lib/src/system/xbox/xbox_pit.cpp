#include "xbox_bus.h"
#include "helpers/scaled.h"
#include <algorithm>
#include <cstdlib>
#include <limits>

namespace XBOX {
static_assert(PIT::hz * PIT::ticks_per == core::timing_hz * PIT::clocks_per);

u64 PIT::deadline() const {
    const u32 clocks = chip.ch[0].next_transition();
    if (clocks == PIT8254::CHANNEL::never) return std::numeric_limits<i64>::max();
    return scaled(observed[0] + clocks, ticks_per, clocks_per - 1, clocks_per).quotient;
}

void PIT::schedule() {
    const u64 due = deadline();
    bus->schedule_deadline(due);
    bus->cpu.refresh_scheduler_deadline();
}

void PIT::advance(u64 now) {
    const u64 clocks = scaled(now, clocks_per, 0, ticks_per).quotient;
    for (u8 n = 0; n < 3; ++n) {
        if (clocks < observed[n]) continue;
        const u64 edges = chip.ch[n].tick(clocks - observed[n]);
        observed[n] = clocks;
        if (!n) {
            if (edges) {
                auto &master = bus->lpc.pic[0];
                if (bus->title_clock_edges_owed && bus->cpu.regs.F.IF && !(master.imr & 1) && !(master.service_blockers() & 1)) {
                    const u64 owed = (master.irr & 1) ? edges : edges - 1;
                    bus->lpc.clock_edges_owed = static_cast<u32>(std::min<u64>(bus->lpc.clock_edges_owed + owed, 1024));
                }
                bus->lpc.set_irq(0, false);
                bus->lpc.set_irq(0, true);
            }
            bus->lpc.set_irq(0, chip.ch[0].out && chip.ch[0].configured);
        }
    }
}

bool PIT::read(u16 port, u8 width, u32 &value) {
    if (width != 1 || port == 0x43) return false; // control port is not a readable register
    advance(bus->now());
    if (!chip.ch[port & 3].configured) return false; // power-on count is undefined
    value = chip.read(port & 3);
    schedule();
    return true;
}

bool PIT::write(u16 port, u8 width, u8 value) {
    if (width != 1) return false;
    const u8 selected = port & 3;
    if (selected == 1 || selected == 2) return false;
    if (selected == 3 && (value >> 6) != 3 && (value >> 6) != 0 && (value & 0x30)) return false;
    if (selected == 3 && (value >> 6) == 3 && (value & 1)) return false;
    if (selected == 0) {
        const auto &c = chip.ch[0];
        if (!c.configured) return false;
        if (c.access != 3 || c.write_high) {
            const u16 reload = c.access == 1 ? value : c.access == 2 ? static_cast<u16>(value) << 8 : static_cast<u16>(value) << 8 | c.write_low;
            if ((c.mode == 2 || c.mode == 3) && reload == 1) return false;
            if (c.bcd()) for (u8 shift = 0; shift < 16; shift += 4) if (((reload >> shift) & 15) > 9) return false;
        }
    }
    advance(bus->now());
    bus->lpc.clock_edges_owed = 0;
    chip.write(selected, value);
    bus->lpc.set_irq(0, chip.ch[0].out && chip.ch[0].configured);
    schedule();
    return true;
}

void PIT::reset() {
    chip.reset();
    observed = {};
}
}
