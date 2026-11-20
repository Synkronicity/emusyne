#include "xbox.h"
#include "helpers/hardware_session.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include <algorithm>
#include <cstring>
#include <limits>

namespace XBOX {
bool core::bus_master_read(void *opaque, u32 address, void *data, u32 size) {
    auto &b = *static_cast<core *>(opaque);
    auto *out = static_cast<u8 *>(data);
    while (size) {
        const u32 run = std::min(size, 0x1000 - (address & 0xfff)), physical = b.ram_backing_address(address);
        if (static_cast<u64>(physical) + run > core::ram_size) return false;
        b.device_read(physical, out, run);
        address += run; out += run; size -= run;
    }
    return true;
}
bool core::bus_master_write(void *opaque, u32 address, const void *data, u32 size) {
    auto &b = *static_cast<core *>(opaque);
    auto *in = static_cast<const u8 *>(data);
    while (size) {
        const u32 run = std::min(size, 0x1000 - (address & 0xfff)), physical = b.ram_backing_address(address);
        if (static_cast<u64>(physical) + run > core::ram_size) return false;
        b.device_write(physical, in, run);
        address += run; in += run; size -= run;
    }
    return true;
}
::USB::OHCI::memory core::usb_memory() { return {this, bus_master_read, bus_master_write}; }
u64 core::usb_deadline() const {
    u64 due = std::numeric_limits<i64>::max();
    for (const auto &host : usb) if (host.next_frame) due = std::min(due, host.next_frame);
    return due;
}
void core::advance_usb(u64 now) {
    bool any = false;
    for (u8 n = 0; n < usb.size(); ++n) {
        auto &host = usb[n];
        bool ran = false;
        while (host.next_frame && host.next_frame <= now) {
            host.next_frame += host.frame_ticks;
            // Without bus mastering the controller cannot reach its lists.
            if (usb_pci[n].command & 4) host.run_frame(usb_memory());
            if (!host.operational()) host.next_frame = 0;
            ran = true;
            if (event_census.on) [[unlikely]] event_census.usb_frames[n]++;
        }
        if (ran) update_usb_irq(n);
        any = any || ran;
    }
    if (any && event_census.on) [[unlikely]] event_census.usb_events++;
}
void core::usb_state_changed(u8 unit, bool was_operational) {
    auto &host = usb[unit];
    if (host.operational() == was_operational) return;
    if (!host.operational()) { host.next_frame = 0; return; }
    // A controller's frame phase is its own on hardware: its first frame comes within a frame of
    // its going operational. The kernel's PIT ticks every millisecond, exactly, 1125 of its
    // 1.125 MHz clocks.
    const u64 at = now(), pit = pit_deadline();
    host.next_frame = pit > at && pit <= at + host.frame_ticks ? pit : (at / host.frame_ticks + 1) * host.frame_ticks;
    schedule_deadline(host.next_frame);
    cpu.refresh_scheduler_deadline();
}
bool core::populate_hardware_session(emulation_session &session, u64 root_device_id, session_error &error) {
    const hardware_catalog &catalog = get_hardware_catalog();
    const device_type_description *controller = catalog.find_device_type({"xbox.controller"});
    if (!controller) {
        error.kind = SEK_unknown_device_type;
        error.item_id = "xbox.controller";
        error.message = "Xbox peripheral type is not registered";
        return false;
    }
    device_instance *pad = session.create_independent_device(*controller, 0, error);
    return pad && session.attach(root_device_id, {"controller.1"}, pad->id, {"usb"}, DR_attached, error);
}
}
