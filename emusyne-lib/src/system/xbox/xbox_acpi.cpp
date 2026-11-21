#include "xbox_bus.h"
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

void core::update_pm_interrupt() {
    const u16 fixed = pm_fixed.status & pm_fixed.enable;
    const u16 selected = (pm_gpe.status & pm_gpe.enable) | (fixed & 0x0700);
    // AMD-family timer/global events always select SCI. Other fixed/GP events select SCI or
    // legacy SMI using PM04.
    set_device_irq(irq_source::sci, (fixed & 0x21) || (selected && (pm1_control & 1)));
    if (selected && !(pm1_control & 1))
        fail(access_kind::pm_event, (lpc_bar & 0xffffff00) + 0x20, selected, 2);
}

void core::latch_pm_event(u16 events) {
    pm_gpe.status |= events; update_pm_interrupt();
}

void core::raise_smc_interrupt(u8 reasons) {
    smbus.smc.interrupt_reasons |= reasons; latch_pm_event(0x0002);
}

void core::move_tray(bool open) {
    if (smbus.smc.tray_open == open) return;
    smbus.smc.tray_open = open; ata.optical.tray_open = open;
    pios.optical_drive.disc_drive.door_open = open;
    if (!open) ata.optical.media_changed = true;
    if (!master_cycles) return;
    if (!open) optical_ready_at = now() + optical_spin_up_ticks;
    smbus.smc.tray_moved(open);
    raise_smc_interrupt(open ? SMC::core::reason_tray_opening : SMC::core::reason_tray_closed);
}

void core::latch_pm_fixed_event(u16 events) {
    pm_fixed.status |= events & 0x8f31; update_pm_interrupt();
}

void core::advance_pm_timer(u64 now) {
    const u64 ticks = static_cast<u64>(static_cast<unsigned __int128>(now) * pm_timer_hz / timing_hz);
    if (ticks < pm_timer_observed) return;
    const bool crossed = ticks / half_period != pm_timer_observed / half_period;
    pm_timer_observed = ticks;
    if (crossed) latch_pm_fixed_event(1);
}

u64 core::pm_deadline() const {
    if (!(pm_fixed.enable & 1) || (pm_fixed.status & 1)) return never;
    const u64 boundary = (pm_timer_observed / half_period + 1) * half_period;
    const auto due = (static_cast<unsigned __int128>(boundary) * timing_hz + pm_timer_hz - 1) / pm_timer_hz;
    return static_cast<u64>(std::min(due, static_cast<unsigned __int128>(never)));
}

void core::pm_schedule() {
    const u64 due = pm_deadline();
    schedule_deadline(due);
    cpu.refresh_scheduler_deadline();
}

bool core::acpi_read(u8 offset, u8 width, u32 &value) {
    if (within(offset, width, 0) || within(offset, width, 0x20)) {
        advance_pm_timer(now());
        const auto &bank = offset < 4 ? pm_fixed : pm_gpe;
        const u32 packed = bank.status | (static_cast<u32>(bank.enable) << 16);
        value = (packed >> ((offset & 3) * 8)) & lane_mask(width);
        return true;
    }
    if ((offset == 4 && (width == 1 || width == 2)) || (offset == 5 && width == 1)) {
        value = (pm1_control >> ((offset - 4) * 8)) & lane_mask(width); return true;
    }
    if ((offset == 0x28 && (width == 1 || width == 2)) || (offset == 0x29 && width == 1)) {
        advance_pm_timer(now());
        // AMD-family PM28 inference: fixed-event summary is combinatorial; these GP status
        // fields alias PM20 even while masked. MCPX's SMC event at PM20 bit1 is not the TCO
        // summary at PM28 bit1.
        const u16 status = (pm_gpe.status & 0x4720) |
                         ((pm_fixed.status & pm_fixed.enable) ? 4 : 0) |
                         (smbus.irq_pending() ? 0x0800 : 0);
        value = (status >> ((offset - 0x28) * 8)) & lane_mask(width);
        return true;
    }
    if (within(offset, width, 8)) {
        advance_pm_timer(now());
        value = (static_cast<u32>(pm_timer_observed) >> ((offset - 8) * 8)) & lane_mask(width);
        return true;
    }
    return false;
}

bool core::acpi_write(u8 offset, u8 width, u32 value) {
    if (within(offset, width, 0) || within(offset, width, 0x20)) {
        const u32 shift = (offset & 3) * 8;
        const u32 mask = lane_mask(width) << shift, bits = (value << shift) & mask;
        auto &bank = offset < 4 ? pm_fixed : pm_gpe;
        const u16 enable = (bank.enable & ~(mask >> 16)) | (bits >> 16);
        if (offset < 4 && (enable & ~0x0721)) return false;
        advance_pm_timer(now());
        bank.status &= ~bits; bank.enable = enable;
        update_pm_interrupt(); pm_schedule(); return true;
    }
    if ((offset == 4 && (width == 1 || width == 2)) || (offset == 5 && width == 1)) {
        const u32 shift = (offset - 4) * 8, mask = lane_mask(width) << shift;
        const u32 next = (pm1_control & ~mask) | ((value << shift) & mask);
        if (next & ~0x1c03u) return false;
        advance_pm_timer(now());
        pm1_control = next; update_pm_interrupt(); pm_schedule(); return true;
    }
    if ((offset == 0x28 && (width == 1 || width == 2)) || (offset == 0x29 && width == 1)) {
        advance_pm_timer(now());
        const u16 bits = (value & lane_mask(width)) << ((offset - 0x28) * 8);
        // Summary and reserved bits ignore writes. Clearing an alias updates the single
        // underlying latch.
        pm_gpe.status &= ~(bits & 0x4720);
        update_pm_interrupt(); pm_schedule(); return true;
    }
    // PM08 is read-only. Writes have no reset/phase side effect.
    return within(offset, width, 8);
}
}
