#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "component/usb/hub.h"
#include "component/usb/ohci.h"
#include "system/xbox/usb/xbox_controller.h"
#include "helpers/device_report_link.h"
#include "host_usb_steel_battalion.h"

// The shared OHCI controller driven the way a host driver drives it, with EDs and TDs in flat
// memory, and the launch Xbox's wiring: its internal hub on root port 1, an Xbox controller (a
// hub with the XID gamepad) on the internal hub's port 3, where front port 1 is wired.
namespace {

void require(bool condition, const char *message) {
    if (condition) return;
    std::fprintf(stderr, "usb failed: %s\n", message);
    std::exit(1);
}

constexpr u32 hcca = 0x1000;
constexpr u32 not_accessed = 0xf;

struct host {
    std::vector<u8> ram = std::vector<u8>(1u << 20);
    USB::OHCI::core hc;
    USB::OHCI::memory memory{this, read, write};
    u32 free = 0x10000;

    static bool read(void *c, u32 address, void *data, u32 size) {
        auto &h = *static_cast<host *>(c);
        if (u64(address) + size > h.ram.size()) return false;
        std::memcpy(data, h.ram.data() + address, size);
        return true;
    }

    static bool write(void *c, u32 address, const void *data, u32 size) {
        auto &h = *static_cast<host *>(c);
        if (u64(address) + size > h.ram.size()) return false;
        std::memcpy(h.ram.data() + address, data, size);
        return true;
    }

    u32 r32(u32 address) const { u32 v; std::memcpy(&v, ram.data() + address, 4); return v; }
    void w32(u32 address, u32 v) { std::memcpy(ram.data() + address, &v, 4); }
    u32 reg(u32 offset) const { u32 v = 0; hc.read(offset, 4, v, 0); return v; }
    // As the board does, a write to HcCommandStatus rings the control and bulk lists' doorbells.
    void reg(u32 offset, u32 v) {
        require(hc.write(offset, 4, v), "register write accepted");
        if (offset == 0x08) hc.service_lists(memory);
    }

    u32 alloc(u32 bytes) { const u32 at = free; free += (bytes + 15) & ~15u; return at; }

    host() {
        hc.frame_ticks = 1;
        hc.reset();
    }

    // The driver's start: an HCCA, an empty periodic table, all lists enabled, operational.
    void start() {
        reg(0x18, hcca);
        for (u32 n = 0; n < 32; ++n) w32(hcca + n * 4, 0);
        reg(0x10, 0x80000000u | 0x42); // MIE, WDH, RHSC
        reg(0x04, 0x80 | 0x04 | 0x10);  // operational, periodic and control lists
    }

    void frames(u32 count) { while (count--) hc.run_frame(memory); }

    // A general TD: direction (0 SETUP, 1 OUT, 2 IN), toggle (2 DATA0, 3 DATA1), interrupt delay.
    u32 td(u32 direction, u32 toggle, u32 delay, u32 buffer, u32 length, bool rounding = true) {
        const u32 at = alloc(16);
        w32(at, (not_accessed << 28) | (toggle << 24) | (delay << 21) | (direction << 19) | (rounding ? 1u << 18 : 0));
        w32(at + 4, length ? buffer : 0);
        w32(at + 8, 0);
        w32(at + 12, length ? buffer + length - 1 : 0);
        return at;
    }

    u32 ed(u8 address, u8 endpoint, u32 packet, u32 head, u32 tail) {
        const u32 at = alloc(16);
        w32(at, address | u32(endpoint) << 7 | packet << 16);
        w32(at + 4, tail);
        w32(at + 8, head);
        w32(at + 12, 0);
        return at;
    }

    // A control transfer on the control list: setup, an optional data stage, status. Returns the
    // IN data and each TD's condition code.
    struct result { std::vector<u8> data; u32 setup_code{}, data_code{}, status_code{}; };
    result control(u8 address, u8 packet, std::array<u8, 8> setup, std::vector<u8> out = {}, u16 in = 0) {
        const u32 setup_buffer = alloc(8);
        std::memcpy(ram.data() + setup_buffer, setup.data(), 8);
        const u32 length = in ? in : u32(out.size());
        const u32 data_buffer = alloc(length ? length : 16);
        if (!out.empty()) std::memcpy(ram.data() + data_buffer, out.data(), out.size());
        const u32 dummy = alloc(16);
        const u32 status = td(in ? 1 : 2, 3, 0, 0, 0);
        const u32 data = length ? td(in ? 2 : 1, 3, 7, data_buffer, length) : 0;
        const u32 first = td(0, 2, 7, setup_buffer, 8);
        w32(first + 8, data ? data : status);
        if (data) w32(data + 8, status);
        w32(status + 8, dummy);
        const u32 list = ed(address, 0, packet, first, dummy);
        reg(0x20, list);
        reg(0x08, 2); // CLF
        for (u32 n = 0; n < 8 && (r32(list + 8) & ~15u) != dummy && !(r32(list + 8) & 1); ++n) frames(1);
        result r;
        r.setup_code = r32(first) >> 28;
        r.data_code = data ? r32(data) >> 28 : 0;
        r.status_code = r32(status) >> 28;
        if (in && data) {
            const u32 cbp = r32(data + 4);
            const u32 moved = cbp ? cbp - data_buffer : length;
            r.data.assign(ram.begin() + data_buffer, ram.begin() + data_buffer + moved);
        }
        return r;
    }

    // One bulk transfer on the bulk list: out's bytes, or up to in bytes back. Returns the IN data
    // and the TD's condition code (in data_code).
    result bulk(u8 address, u8 endpoint, std::vector<u8> out, u32 in = 0) {
        const u32 length = in ? in : u32(out.size());
        const u32 buffer = alloc(length ? length : 16);
        if (!out.empty()) std::memcpy(ram.data() + buffer, out.data(), out.size());
        const u32 dummy = alloc(16);
        const u32 data = td(in ? 2 : 1, 0, 0, buffer, length);
        w32(data + 8, dummy);
        const u32 list = ed(address, endpoint, 64, data, dummy);
        reg(0x28, list);
        reg(0x08, 4); // BLF
        for (u32 n = 0; n < 8 && (r32(list + 8) & ~15u) != dummy && !(r32(list + 8) & 1); ++n) frames(1);
        result r;
        r.data_code = r32(data) >> 28;
        if (in) {
            const u32 cbp = r32(data + 4);
            r.data.assign(ram.begin() + buffer, ram.begin() + buffer + (cbp ? cbp - buffer : length));
        }
        return r;
    }
};

std::array<u8, 8> setup(u8 type, u8 request, u16 value, u16 index, u16 length) {
    return {type, request, u8(value), u8(value >> 8), u8(index), u8(index >> 8), u8(length), u8(length >> 8)};
}

struct rig {
    host h;
    USB::hub internal{0x045e, 0x0287, 4, 0, false};
    XBOX::USB::controller pad{0};
    rig() {
        h.hc.attach(0, &internal);
        internal.attach(3, &pad.hub);
    }

    HID_digital_button &button(const char *name) {
        for (auto &b : pad.hid.controller.digital_buttons)
            if (!std::strcmp(b.name, name)) return b;
        require(false, "button exists");
        std::abort();
    }

    HID_analog_axis &axis(const char *name) {
        for (auto &a : pad.hid.controller.analog_axes)
            if (!std::strcmp(a.name, name)) return a;
        require(false, "axis exists");
        std::abort();
    }

    void port_reset() {
        h.reg(0x54, 0x10);
        h.frames(10);
    }
};

void root_hub() {
    rig r;
    require((r.h.reg(0x48) & 0xff) == 4, "USB0-style controller reports four root ports");
    require(r.h.reg(0x54) == 0x10101, "the internal hub shows as connected with a change, powered");
    require(r.h.hc.interrupt_status & 0x40, "the connection raises a root hub status change");
    r.h.start();
    r.h.reg(0x54, 0x10000); // clear CSC
    r.h.reg(0x0c, 0x40);
    r.h.reg(0x58, 0x10);
    require(r.h.reg(0x58) & 0x10000, "resetting an empty port reports the missing connection");
    r.h.reg(0x54, 0x10);
    require(r.h.reg(0x54) & 0x10, "a port reset is in progress");
    r.h.frames(9);
    require(!(r.h.reg(0x54) & 2), "the port stays disabled until the reset ends");
    r.h.frames(1);
    require((r.h.reg(0x54) & 0x100013) == 0x100003, "10 ms later the port is enabled with a reset change");
    require(r.h.hc.interrupt_status & 0x40, "the reset's end raises a root hub status change");
    r.h.hc.attach(0, nullptr);
    require((r.h.reg(0x54) & 0x30003) == 0x30000, "unplugging reports the connection and enable changes");
}

// A hub at the default address becomes address, is configured, powers its ports and reports the
// device on port child, which it then resets.
void open_hub(rig &r, u8 address, u8 ports, u8 fixed, u8 child) {
    auto d = r.h.control(0, 8, setup(0x80, 6, 0x0100, 0, 8), {}, 8);
    require(d.setup_code == 0 && d.data_code == 0 && d.status_code == 0, "hub GET_DESCRIPTOR completes");
    require(d.data.size() == 8 && d.data[4] == 9 && d.data[7] == 8, "a hub's device descriptor: hub class, 8-byte EP0");
    require(r.h.control(0, 8, setup(0, 5, address, 0, 0)).status_code == 0, "hub SET_ADDRESS");
    require(r.h.control(0, 8, setup(0x80, 6, 0x0100, 0, 18), {}, 18).setup_code == 5,
            "nothing answers the default address once the hub has its own");
    d = r.h.control(address, 8, setup(0x80, 6, 0x0200, 0, 255), {}, 255);
    require(d.data.size() == 25 && d.data[14] == 9 && d.data[20] == 0x81, "hub configuration: one hub interface, status endpoint 81h");
    require(r.h.control(address, 8, setup(0, 9, 1, 0, 0)).status_code == 0, "hub SET_CONFIGURATION");
    d = r.h.control(address, 8, setup(0xa0, 6, 0x2900, 0, 9), {}, 9);
    require(d.data.size() == 9 && d.data[2] == ports && d.data[7] == fixed, "hub descriptor: port count and fixed ports");
    for (u16 port = 1; port <= ports; ++port)
        require(r.h.control(address, 8, setup(0x23, 3, 8, port, 0)).status_code == 0, "SET_FEATURE(PORT_POWER)");
    // The status change endpoint names the port with the device on it.
    const u32 dummy = r.h.alloc(16), buffer = r.h.alloc(16);
    const u32 poll = r.h.td(2, 2, 0, buffer, 1);
    r.h.w32(poll + 8, dummy);
    const u32 interrupt = r.h.ed(address, 1, 8, poll, dummy);
    for (u32 n = 0; n < 32; ++n) r.h.w32(hcca + n * 4, interrupt);
    r.h.frames(1);
    require((r.h.r32(poll) >> 28) == 0 && r.h.ram[buffer] == u8(1u << child), "the hub reports a change on the device's port");
    d = r.h.control(address, 8, setup(0xa3, 0, 0, child, 4), {}, 4);
    require(d.data.size() == 4 && d.data[0] == 0x01 && d.data[1] == 0x01 && d.data[2] == 0x01,
            "the port: connected and powered, connection changed");
    require(r.h.control(address, 8, setup(0x23, 1, 16, child, 0)).status_code == 0, "CLEAR_FEATURE(C_PORT_CONNECTION)");
    require(r.h.control(address, 8, setup(0x23, 3, 4, child, 0)).status_code == 0, "SET_FEATURE(PORT_RESET)");
    r.h.frames(10);
    d = r.h.control(address, 8, setup(0xa3, 0, 0, child, 4), {}, 4);
    require(d.data[0] == 0x03 && d.data[2] == 0x10, "the port enabled after its reset, with a reset change");
    for (u32 n = 0; n < 32; ++n) r.h.w32(hcca + n * 4, 0);
}

// Everything a host driver does to reach the gamepad: the internal hub, the controller's hub on
// its port 3, then the gamepad on that hub's port 1, at address 3.
void enumerate(rig &r) {
    r.h.start();
    r.port_reset();
    open_hub(r, 1, 4, 0, 3);
    open_hub(r, 2, 3, 0x02, 1);
    auto d = r.h.control(0, 8, setup(0x80, 6, 0x0100, 0, 8), {}, 8);
    require(d.data.size() == 8 && d.data[7] == 64, "the gamepad's first 8 bytes name a 64-byte EP0");
    require(r.h.control(0, 64, setup(0, 5, 3, 0, 0)).status_code == 0, "gamepad SET_ADDRESS");
    d = r.h.control(3, 64, setup(0x80, 6, 0x0100, 0, 18), {}, 18);
    require(d.data.size() == 18 && d.data[8] == 0x5e && d.data[9] == 0x04 && d.data[10] == 0x02 && d.data[11] == 0x02,
            "the gamepad is Microsoft's 0202h");
    d = r.h.control(3, 64, setup(0x80, 6, 0x0200, 0, 255), {}, 255);
    require(d.data.size() == 32 && d.data[14] == 0x58 && d.data[15] == 0x42 && d.data[20] == 0x82 && d.data[27] == 0x02,
            "XID interface 58h/42h with endpoints 82h and 02h");
    require(r.h.control(3, 64, setup(0, 9, 1, 0, 0)).status_code == 0, "gamepad SET_CONFIGURATION");
    d = r.h.control(3, 64, setup(0xc1, 6, 0x4200, 0, 16), {}, 16);
    require(d.data.size() == 16 && d.data[1] == 0x42 && d.data[4] == 1 && d.data[6] == 20 && d.data[7] == 6,
            "XID descriptor: a gamepad with 20-byte input and 6-byte output reports");
    d = r.h.control(3, 64, setup(0xc1, 1, 0x0300, 0, 20), {}, 20);
    require(d.data_code == 4, "an unknown XID request stalls");
}

void gamepad_reports() {
    rig r;
    enumerate(r);
    const u32 dummy = r.h.alloc(16);
    const u32 buffer = r.h.alloc(32);
    const auto poll = [&] {
        const u32 t = r.h.td(2, 2, 0, buffer, 32);
        r.h.w32(t + 8, dummy);
        return t;
    };
    u32 t = poll();
    const u32 interrupt = r.h.ed(3, 2, 32, t, dummy);
    for (u32 n = 0; n < 32; ++n) r.h.w32(hcca + n * 4, interrupt);
    r.h.frames(1);
    require((r.h.r32(t) >> 28) == 0 && r.h.r32(t + 4) == buffer + 20, "the first poll gets a 20-byte report");
    const u8 *report = r.h.ram.data() + buffer;
    require(report[0] == 0 && report[1] == 20 && report[2] == 0 && report[4] == 0 && report[12] == 0 && report[13] == 0,
            "at rest: no buttons, centred sticks");
    t = poll();
    r.h.w32(interrupt + 8, t);
    r.h.frames(1);
    require((r.h.r32(t) >> 28) == not_accessed, "an unchanged pad NAKs the poll");
    r.button("a").state = 1;
    r.button("up").state = 1;
    r.button("back").state = 1;
    r.axis("left_stick_x").value = 0;
    r.axis("left_stick_y").value = 0;
    r.axis("right_trigger").value = 65535;
    r.h.frames(1);
    require((r.h.r32(t) >> 28) == 0, "a change completes the waiting poll");
    require(report[2] == 0x21 && report[4] == 0xff && report[11] == 0xff, "up and BACK, A and the right trigger at full");
    const i16 x = i16(report[12] | report[13] << 8), y = i16(report[14] | report[15] << 8);
    require(x == -32768 && y == 32767, "the left stick fully left is -32768, fully up +32767");
    // Rumble: SET_REPORT on the control pipe and the output endpoint alike.
    require(r.h.control(3, 64, setup(0x21, 9, 0x0200, 0, 6), {0, 6, 0x34, 0x12, 0x78, 0x56}).status_code == 0,
            "SET_REPORT carries a rumble report");
    require(r.pad.pad.rumble[0] == 0x1234 && r.pad.pad.rumble[1] == 0x5678, "the motors take the report's strengths");
    const auto &played = r.pad.hid.controller.rumble;
    require(played.seq == 1 && played.duration_ms == 0 && played.low > 0.07f && played.low < 0.072f &&
            played.high > 0.33f && played.high < 0.34f, "the host's controller plays them until the next report");
    require(r.h.control(3, 64, setup(0x21, 9, 0x0200, 0, 6), {0, 6, 0x34, 0x12, 0x78, 0x56}).status_code == 0 &&
            played.seq == 1, "a report that changes nothing is not played again");
}

void done_queue() {
    rig r;
    r.h.start();
    r.port_reset();
    r.h.reg(0x0c, 0xffffffffu);
    const u32 frame = r.h.hc.frame_number;
    auto d = r.h.control(0, 8, setup(0x80, 6, 0x0100, 0, 18), {}, 18);
    require(d.status_code == 0, "a transfer retires");
    require(r.h.hc.frame_number == frame, "a transfer queued mid-frame retires at its doorbell, in that frame");
    require(!(r.h.hc.interrupt_status & 2) && r.h.hc.done_head, "retired TDs wait in HcDoneHead for the frame's end");
    r.h.frames(1);
    require(r.h.hc.interrupt_status & 2, "its status TD (no delay) is written back at the next frame boundary");
    const u32 head = r.h.r32(hcca + 0x84) & ~15u;
    require(head && (r.h.r32(head) >> 28) == 0, "HccaDoneHead names the last retired TD");
    require(!r.h.hc.done_head, "HcDoneHead empties once written back");
    // A transfer to an address nobody holds. Its SETUP TD asks for no interrupt, but an error is
    // written back at the next frame anyway: nothing else on its halted ED will retire.
    r.h.reg(0x0c, 2);
    d = r.h.control(9, 8, setup(0x80, 6, 0x0100, 0, 18), {}, 18);
    require(d.setup_code == 5, "no device at that address: DeviceNotResponding");
    r.h.frames(1);
    require(r.h.hc.interrupt_status & 2, "the error reaches the done queue at the next frame boundary");
}

}

// A memory unit's SCSI command over bulk-only transport at address: the command block, its data
// (out, or in bytes back) and its status block.
struct scsi_result { std::vector<u8> data; u32 status{0xff}, residue{}; };
scsi_result scsi(rig &r, u8 address, std::vector<u8> command, std::vector<u8> out = {}, u32 in = 0) {
    static u32 tag = 1;
    std::vector<u8> block(31, 0);
    const auto put32 = [&](u32 at, u32 v) { for (u32 n = 0; n < 4; ++n) block[at + n] = u8(v >> (8 * n)); };
    put32(0, 0x43425355);
    put32(4, tag);
    put32(8, in ? in : u32(out.size()));
    block[12] = in ? 0x80 : 0;
    block[14] = u8(command.size());
    std::copy(command.begin(), command.end(), block.begin() + 15);
    require(r.h.bulk(address, 2, block).data_code == 0, "the command block goes out");
    scsi_result result;
    if (in) {
        auto d = r.h.bulk(address, 1, {}, in);
        require(d.data_code == 0, "the data comes in");
        result.data = d.data;
    } else if (!out.empty()) {
        require(r.h.bulk(address, 2, out).data_code == 0, "the data goes out");
    }
    const auto status = r.h.bulk(address, 1, {}, 13);
    require(status.data_code == 0 && status.data.size() == 13, "a 13-byte status block comes back");
    const auto get32 = [&](u32 at) { u32 v = 0; for (u32 n = 0; n < 4; ++n) v |= u32(status.data[at + n]) << (8 * n); return v; };
    require(get32(0) == 0x53425355 && get32(4) == tag, "the status block's signature and the command's tag");
    result.residue = get32(8);
    result.status = status.data[12];
    ++tag;
    return result;
}

// A card mounted in slot A after the controller is up shows on the hub's port 2: the host resets
// and enumerates the unit, which then serves the SCSI block commands over its 512-byte sectors.
void memory_units() {
    rig r;
    enumerate(r);
    r.h.reg(0x04, r.h.reg(0x04) | 0x20); // bulk list
    XBOX::USB::memory_unit unit{1};
    std::vector<u8> card(XBOX::USB::memory_unit::card_size, 0);
    auto &store = unit.storage.removable_storage.store;
    std::memcpy(card.data(), store.init_data, store.init_data_size);
    store.data = card.data();
    store.actual_size = card.size();
    store.ready_to_use = true;
    r.pad.slots[0] = &unit;
    unit.storage.connected = true;
    r.pad.name_slots();
    require(!std::strcmp(unit.storage.removable_storage.slot_id, "1A") && !unit.storage.removable_storage.per_game_capable,
            "slot A of controller 1 is 1A, the console's card");
    r.h.frames(1);
    // The controller's hub reports the change on port 2; the host resets the port.
    const u32 dummy = r.h.alloc(16), buffer = r.h.alloc(16);
    const u32 poll = r.h.td(2, 2, 0, buffer, 1);
    r.h.w32(poll + 8, dummy);
    const u32 interrupt = r.h.ed(2, 1, 8, poll, dummy);
    for (u32 n = 0; n < 32; ++n) r.h.w32(hcca + n * 4, interrupt);
    r.h.frames(1);
    require((r.h.r32(poll) >> 28) == 0 && (r.h.ram[buffer] & 0x04), "the controller's hub reports port 2");
    for (u32 n = 0; n < 32; ++n) r.h.w32(hcca + n * 4, 0);
    auto d = r.h.control(2, 8, setup(0xa3, 0, 0, 2, 4), {}, 4);
    require(d.data.size() == 4 && (d.data[0] & 1) && (d.data[2] & 1), "port 2: connected, connection changed");
    require(r.h.control(2, 8, setup(0x23, 1, 16, 2, 0)).status_code == 0, "CLEAR_FEATURE(C_PORT_CONNECTION)");
    require(r.h.control(2, 8, setup(0x23, 3, 4, 2, 0)).status_code == 0, "SET_FEATURE(PORT_RESET)");
    r.h.frames(10);
    d = r.h.control(0, 8, setup(0x80, 6, 0x0100, 0, 8), {}, 8);
    require(d.data.size() == 8 && d.data[7] == 64, "the unit's first 8 bytes name a 64-byte EP0");
    require(r.h.control(0, 64, setup(0, 5, 4, 0, 0)).status_code == 0, "unit SET_ADDRESS");
    d = r.h.control(4, 64, setup(0x80, 6, 0x0100, 0, 18), {}, 18);
    require(d.data.size() == 18 && d.data[8] == 0x5e && d.data[9] == 0x04 && d.data[10] == 0x80 && d.data[11] == 0x02,
            "the unit is Microsoft's 0280h");
    d = r.h.control(4, 64, setup(0x80, 6, 0x0200, 0, 255), {}, 255);
    require(d.data.size() == 32 && d.data[14] == 0x08 && d.data[15] == 0x42 && d.data[16] == 0x50 && d.data[20] == 0x81 &&
            d.data[27] == 0x02, "mass storage 08h/42h, bulk-only, endpoints 81h and 02h");
    require(r.h.control(4, 64, setup(0, 9, 1, 0, 0)).status_code == 0, "unit SET_CONFIGURATION");
    d = r.h.control(4, 64, setup(0xa1, 0xfe, 0, 0, 1), {}, 1);
    require(d.data.size() == 1 && d.data[0] == 0, "one logical unit");
    // SCSI.
    auto x = scsi(r, 4, {0x12, 0, 0, 0, 36, 0}, {}, 36);
    require(x.status == 0 && x.data.size() == 36 && x.data[0] == 0 && x.data[1] == 0x80, "INQUIRY: removable direct access");
    x = scsi(r, 4, {0x00, 0, 0, 0, 0, 0});
    require(x.status == 0, "TEST UNIT READY with a card");
    x = scsi(r, 4, {0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0}, {}, 8);
    require(x.status == 0 && x.data.size() == 8 && x.data[0] == 0 && x.data[1] == 0 && x.data[2] == 0x3f && x.data[3] == 0xff &&
            x.data[6] == 2 && x.data[7] == 0, "READ CAPACITY: 16384 sectors of 512 bytes");
    x = scsi(r, 4, {0x28, 0, 0, 0, 0, 0, 0, 0, 1, 0}, {}, 512);
    require(x.status == 0 && x.data.size() == 512 && !std::memcmp(x.data.data(), "FATX", 4) && x.data[8] == 4 && x.data[12] == 1,
            "a new card is formatted: FATX, clusters of four 4 KB pages, the root directory in cluster 1");
    x = scsi(r, 4, {0x28, 0, 0, 0, 0, 8, 0, 0, 1, 0}, {}, 512);
    require(x.data[0] == 0xf8 && x.data[1] == 0xff && x.data[2] == 0xff && x.data[3] == 0xff && x.data[4] == 0,
            "its FAT: the media entry, the root directory's one cluster, the rest free");
    x = scsi(r, 4, {0x28, 0, 0, 0, 0, 16, 0, 0, 1, 0}, {}, 512);
    require(x.data[0] == 0xff, "its root directory is empty");
    std::vector<u8> pattern(1024);
    for (u32 n = 0; n < pattern.size(); ++n) pattern[n] = u8(n * 7 + 3);
    store.dirty = false;
    x = scsi(r, 4, {0x2a, 0, 0, 0, 0, 100, 0, 0, 2, 0}, pattern);
    require(x.status == 0 && x.residue == 0 && store.dirty, "WRITE(10) of two sectors dirties the card");
    require(!std::memcmp(card.data() + 100 * 512, pattern.data(), pattern.size()), "the sectors land on the card");
    x = scsi(r, 4, {0x28, 0, 0, 0, 0, 100, 0, 0, 2, 0}, {}, 1024);
    require(x.status == 0 && x.data == pattern, "READ(10) gives them back");
    x = scsi(r, 4, {0x28, 0, 0, 0, 0x3f, 0xff, 0, 0, 2, 0}, {}, 1024);
    require(x.status == 1 && x.residue == 1024, "a read past the end fails, its data all padding");
    x = scsi(r, 4, {0x03, 0, 0, 0, 18, 0}, {}, 18);
    require(x.status == 0 && x.data[2] == 5 && x.data[12] == 0x21, "REQUEST SENSE: ILLEGAL REQUEST, LBA out of range");
    x = scsi(r, 4, {0x99, 0, 0, 0, 0, 0});
    require(x.status == 1, "an unknown command fails");
    x = scsi(r, 4, {0x03, 0, 0, 0, 18, 0}, {}, 18);
    require(x.data[2] == 5 && x.data[12] == 0x20, "REQUEST SENSE: invalid command operation code");
    // Ejecting the card takes the unit out of its slot.
    unit.storage.connected = false;
    r.h.frames(1);
    d = r.h.control(2, 8, setup(0xa3, 0, 0, 2, 4), {}, 4);
    require(!(d.data[0] & 1) && (d.data[2] & 1), "port 2: disconnected, connection changed");
    r.pad.slots[0] = nullptr;
    store.data = nullptr;
    store.ready_to_use = false;
}

// A light gun on the controller's hub: the Blaster's identity, the light-gun XID subtype, the aim across the
// picture in the left stick's fields with ONSCREEN, and the calibration report acknowledged.
void light_gun() {
    host h;
    USB::hub internal{0x045e, 0x0287, 4, 0, false};
    XBOX::USB::controller gun{0, true};
    h.hc.attach(0, &internal);
    internal.attach(3, &gun.hub);
    h.start();
    h.reg(0x54, 0x10);
    h.frames(10);
    // The internal hub, then the gun's own hub on its port 3, each addressed, configured and powered.
    const auto open = [&](u8 address, u8 ports, u8 child) {
        require(h.control(0, 8, setup(0, 5, address, 0, 0)).status_code == 0, "hub SET_ADDRESS");
        require(h.control(address, 8, setup(0, 9, 1, 0, 0)).status_code == 0, "hub SET_CONFIGURATION");
        for (u16 port = 1; port <= ports; ++port)
            require(h.control(address, 8, setup(0x23, 3, 8, port, 0)).status_code == 0, "SET_FEATURE(PORT_POWER)");
        require(h.control(address, 8, setup(0x23, 3, 4, child, 0)).status_code == 0, "SET_FEATURE(PORT_RESET)");
        h.frames(10);
    };
    open(1, 4, 3);
    open(2, 3, 1);
    require(h.control(0, 64, setup(0, 5, 3, 0, 0)).status_code == 0, "gun SET_ADDRESS");
    auto d = h.control(3, 64, setup(0x80, 6, 0x0100, 0, 18), {}, 18);
    require(d.data.size() == 18 && d.data[8] == 0x38 && d.data[9] == 0x07 && d.data[10] == 0x88 && d.data[11] == 0x45,
            "the gun is Mad Catz's Blaster, 0738:4588");
    require(h.control(3, 64, setup(0, 9, 1, 0, 0)).status_code == 0, "gun SET_CONFIGURATION");
    d = h.control(3, 64, setup(0xc1, 6, 0x4200, 0, 16), {}, 16);
    require(d.data.size() == 16 && d.data[4] == 1 && d.data[5] == 0x50, "XID descriptor: a game controller, light-gun subtype 50h");
    auto &aim = gun.hid.lightgun;
    aim.params.width = 640;
    aim.params.height = 480;
    const auto report = [&] {
        d = h.control(3, 64, setup(0xa1, 1, 0x0100, 0, 20), {}, 20);
        require(d.data.size() == 20, "GET_REPORT gives the 20-byte report");
        return d.data;
    };
    auto r = report();
    require(!(r[3] & 0x20) && r[12] == 0 && r[13] == 0 && r[14] == 0 && r[15] == 0, "off the picture: 0, 0, ONSCREEN clear");
    aim.aim.onscreen = 1;
    aim.aim.x = 0;
    aim.aim.y = 0;
    aim.aim.trigger = 1;
    r = report();
    i16 x = i16(r[12] | r[13] << 8), y = i16(r[14] | r[15] << 8);
    require((r[3] & 0x20) && r[4] == 0xff, "on the picture: ONSCREEN, the trigger as A");
    require(x < -32600 && y > 32600, "the top-left pixel is the left and top edges");
    aim.aim.x = 320;
    aim.aim.y = 240;
    aim.aim.trigger = 0;
    r = report();
    x = i16(r[12] | r[13] << 8);
    y = i16(r[14] | r[15] << 8);
    require(r[4] == 0 && x > 0 && x < 200 && y < 0 && y > -200, "the centre pixel is the picture's centre");
    require(h.control(3, 64, setup(0x21, 9, 0x0201, 0, 10), {1, 10, 0x10, 0, 0xf0, 0xff, 0x58, 0x9e, 0xa8, 0x61})
                .status_code == 0, "the calibration report is acknowledged");
    require(gun.pad.calibration[0] == 16 && gun.pad.calibration[1] == -16 && gun.pad.calibration[2] == -25000 &&
            gun.pad.calibration[3] == 25000, "the calibration offsets are kept");
}

// The Communicator on a root port: its descriptors, the rate and AGC features, then isochronous packets both ways.
void communicator() {
    host h;
    XBOX::USB::communicator voice{0};
    voice.voice.connected = voice.voice.enabled = true;
    h.hc.attach(1, &voice);
    h.start();
    h.reg(0x04, 0x80 | 0x04 | 0x08 | 0x10); // operational, periodic, isochronous and control lists
    h.reg(0x58, 0x10);
    h.frames(10);
    auto d = h.control(0, 8, setup(0x80, 6, 0x0100, 0, 18), {}, 18);
    require(d.data.size() == 18 && d.data[7] == 8 && d.data[8] == 0x5e && d.data[10] == 0x83 && d.data[11] == 0x02,
            "the Communicator is Microsoft's 0283h with an 8-byte EP0");
    require(h.control(0, 8, setup(0, 5, 5, 0, 0)).status_code == 0, "Communicator SET_ADDRESS");
    d = h.control(5, 8, setup(0x80, 6, 0x0200, 0, 80), {}, 80);
    require(d.data.size() == 45 && d.data[14] == 0x78 && d.data[20] == 0x04 && d.data[21] == 0x05 && d.data[22] == 48 &&
            d.data[38] == 0x85, "two class-78h interfaces: isochronous OUT 04h and IN 85h, 48 bytes");
    require(h.control(5, 8, setup(0, 9, 1, 0, 0)).status_code == 0, "Communicator SET_CONFIGURATION");
    require(voice.rate() == 16000, "16 kHz from power-up");
    require(h.control(5, 8, setup(0x41, 3, 0x0104, 0, 0)).status_code == 0 && voice.rate() == 24000, "the rate feature sets 24 kHz");
    require(h.control(5, 8, setup(0x41, 3, 0x0105, 0, 0)).setup_code == 4 || voice.rate() == 24000, "an unknown rate is refused");
    require(h.control(5, 8, setup(0x41, 3, 0x0102, 1, 0)).status_code == 0, "AGC on");
    require(h.control(5, 8, setup(0x41, 3, 0x0102, 0, 0)).status_code == 0 && voice.rate() == 16000, "back to 16 kHz");
    // An isochronous TD of two 32-byte packets on the microphone's endpoint, from the next frame.
    const auto iso = [&](u8 endpoint, bool in, u32 buffer) {
        const u32 dummy = h.alloc(32), at = (h.alloc(64) + 31) & ~31u;
        const u32 start = (h.hc.frame_number + 1) & 0xffff;
        h.w32(at, (not_accessed << 28) | (1u << 24) | (0u << 21) | start);
        h.w32(at + 4, buffer & ~0xfffu);
        h.w32(at + 8, dummy);
        h.w32(at + 12, buffer + 63);
        h.w32(at + 16, ((0xe000u | ((buffer + 32) & 0xfff)) << 16) | 0xe000u | (buffer & 0xfff));
        h.w32(at + 20, 0);
        const u32 list = h.ed(5, endpoint, 48, at, dummy);
        h.w32(list, h.r32(list) | (1u << 15) | ((in ? 2u : 1u) << 11));
        for (u32 n = 0; n < 32; ++n) h.w32(hcca + n * 4, list);
        return at;
    };
    h.alloc(4096);
    const u32 in_buffer = (h.alloc(8192) + 4095) & ~4095u;
    std::vector<f32> spoken(64, 0.5f);
    const auto sample = [&](u32 n) { return i16(h.ram[in_buffer + 2 * n] | h.ram[in_buffer + 2 * n + 1] << 8); };
    voice.mic.push(spoken.data(), 24);
    voice.frame_boundary(false);
    u32 td = iso(5, true, in_buffer);
    h.frames(2);
    require((h.r32(td) >> 28) == 0, "the microphone's TD retires after its two packets");
    require((h.r32(td + 16) & 0xffff) == 32 && (h.r32(td + 16) >> 16) == 32, "each packet: no error, 32 bytes");
    require(sample(0) == 0 && sample(31) == 0, "silence until a 2 ms cushion waits past a packet's samples");
    voice.mic.push(spoken.data(), 24);
    td = iso(5, true, in_buffer);
    h.frames(2);
    require(sample(0) > 0 && sample(0) < 2000 && sample(15) > 15000, "then host samples come, faded in over 1 ms");
    require(sample(16) > 16000 && sample(16) < 16500 && sample(31) == sample(16), "as 16-bit PCM");
    // Fixed timing: samples the host delivers mid-frame wait for the next frame's start; past what was there the
    // microphone runs dry, and comes back faded in once a larger cushion waits.
    voice.frame_boundary(true);
    voice.mic.push(spoken.data(), 64);
    td = iso(5, true, in_buffer);
    h.frames(2);
    require(sample(0) > 16000 && sample(16) == 0 && sample(31) == 0, "a frame uses what was there at its start");
    voice.frame_boundary(true);
    td = iso(5, true, in_buffer);
    h.frames(2);
    require(sample(0) < 2000 && sample(16) > 16000, "the next frame has them");
    // The earpiece: an OUT TD's samples reach the host at the next frame's start (fixed timing).
    for (u32 n = 0; n < 32; ++n) { h.ram[in_buffer + 2 * n] = 0; h.ram[in_buffer + 2 * n + 1] = 0x40; }
    td = iso(4, false, in_buffer);
    h.frames(2);
    require((h.r32(td) >> 28) == 0, "the earpiece's TD retires");
    require(voice.headset.available() == 0, "the frame's earpiece samples wait for its end");
    voice.frame_boundary(true);
    f32 heard[64]{};
    require(voice.headset.pop(heard, 64) == 32 && heard[0] == 0.5f, "then the host gets them");
}

// The Steel Battalion controller straight on the internal hub's port 3: its identity, its own XID type, the rest
// report, buttons, a toggle switch, the tuner and gear lever, the axes, and its lamps.
void steel_battalion() {
    host h;
    USB::hub internal{0x045e, 0x0287, 4, 0, false};
    XBOX::USB::steel_battalion sbc{0};
    h.hc.attach(0, &internal);
    internal.attach(3, &sbc);
    h.start();
    h.reg(0x54, 0x10);
    h.frames(10);
    require(h.control(0, 8, setup(0, 5, 1, 0, 0)).status_code == 0, "hub SET_ADDRESS");
    require(h.control(1, 8, setup(0, 9, 1, 0, 0)).status_code == 0, "hub SET_CONFIGURATION");
    for (u16 port = 1; port <= 4; ++port)
        require(h.control(1, 8, setup(0x23, 3, 8, port, 0)).status_code == 0, "SET_FEATURE(PORT_POWER)");
    require(h.control(1, 8, setup(0x23, 3, 4, 3, 0)).status_code == 0, "SET_FEATURE(PORT_RESET)");
    h.frames(10);
    auto d = h.control(0, 8, setup(0x80, 6, 0x0100, 0, 18), {}, 18);
    require(d.data.size() == 18 && d.data[7] == 8 && d.data[8] == 0x7b && d.data[9] == 0x0a && d.data[10] == 0x00 &&
            d.data[11] == 0xd0, "the controller is 0A7B:D000 with an 8-byte EP0, no hub before it");
    require(h.control(0, 8, setup(0, 5, 3, 0, 0)).status_code == 0, "controller SET_ADDRESS");
    d = h.control(3, 8, setup(0x80, 6, 0x0200, 0, 80), {}, 80);
    require(d.data.size() == 32 && d.data[14] == 0x58 && d.data[20] == 0x82 && d.data[27] == 0x01,
            "one XID interface, input on 82h, lamps on 01h");
    require(h.control(3, 8, setup(0, 9, 1, 0, 0)).status_code == 0, "controller SET_CONFIGURATION");
    d = h.control(3, 8, setup(0xc1, 6, 0x4200, 0, 16), {}, 16);
    require(d.data.size() == 16 && d.data[4] == 0x80 && d.data[5] == 0x01 && d.data[6] == 26 && d.data[7] == 22,
            "XID type 80h, subtype 01h, 26-byte input and 22-byte output reports");
    const auto report = [&] {
        sbc.frame();
        d = h.control(3, 8, setup(0xa1, 1, 0x0100, 0, 26), {}, 26);
        require(d.data.size() == 26, "GET_REPORT gives the 26-byte report");
        return d.data;
    };
    auto r = report();
    require(r[1] == 26 && r[2] == 0 && r[6] == 0 && r[9] == 0x80 && r[11] == 0x80 && r[12] == 0 && r[13] == 0 &&
            r[18] == 0 && r[24] == 0 && r[25] == 0xff, "at rest: aim centered, levers centered, pedals up, gear N");
    auto &c = sbc.hid.controller;
    c.digital_buttons[3].state = 1; // eject
    c.digital_buttons[XBOX::USB::steel_battalion::momentary_buttons].state = 1; // filter control
    r = report();
    require(r[2] == 0x08 && r[6] == 0x04, "eject is byte 2 bit 3; a toggle press switches it on (byte 6 bit 2)");
    c.digital_buttons[XBOX::USB::steel_battalion::momentary_buttons].state = 0;
    c.digital_buttons[3].state = 0;
    r = report();
    require(r[2] == 0 && r[6] == 0x04, "the toggle stays on after the press");
    c.digital_buttons[XBOX::USB::steel_battalion::tuner_left].state = 1;
    c.digital_buttons[XBOX::USB::steel_battalion::gear_down].state = 1;
    r = report();
    require(r[24] == 15 && r[25] == 0xfe, "the tuner turns past 0 to 15; the gear lever goes from N to R");
    c.digital_buttons[XBOX::USB::steel_battalion::tuner_left].state = 0;
    c.digital_buttons[XBOX::USB::steel_battalion::gear_down].state = 0;
    auto &gear = c.analog_axes[XBOX::USB::steel_battalion::gear_axis];
    gear.virtual_active = 1; gear.virtual_value = 6; gear.value = 6;
    c.analog_axes[XBOX::USB::steel_battalion::rotation].value = 0;
    c.analog_axes[XBOX::USB::steel_battalion::pedal_right].value = 65535;
    r = report();
    require(r[25] == 5, "a panel puts the gear lever in fifth");
    require(i16(r[12] | r[13] << 8) == -32767 && (r[22] | r[23] << 8) == 0xff00, "rotation full left, accelerator floored");
    std::vector<u8> lamps(22, 0);
    lamps[1] = 22;
    lamps[2] = 0x0f; // lamp 4, eject, full; lamp 5 off
    lamps[20] = 0xa0; // lamp 41, fifth gear, at 10
    require(h.control(3, 8, setup(0x21, 9, 0x0200, 0, 22), lamps).status_code == 0, "SET_REPORT lights lamps");
    require(c.indicators[4] == 15 && c.indicators[5] == 0 && c.indicators[41] == 10, "each lamp takes its nibble");
    require(c.indicators[XBOX::USB::steel_battalion::toggle_indicator] == 1 &&
            c.indicators[XBOX::USB::steel_battalion::gear_indicator] == 6, "the panel can read the toggles and gear");
}

// The karaoke microphone module on a root port: its identity and strings, one class-79h interface, 48 kHz packets on
// its isochronous IN endpoint 1, and the rate a smaller packet names.
void karaoke_microphone() {
    host h;
    XBOX::USB::communicator mic{0, XBOX::USB::communicator::variant::karaoke};
    mic.voice.connected = mic.voice.enabled = true;
    require(!mic.voice.voice.headset && mic.rate() == 48000, "no earpiece, 48 kHz");
    h.hc.attach(1, &mic);
    h.start();
    h.reg(0x04, 0x80 | 0x04 | 0x08 | 0x10);
    h.reg(0x58, 0x10);
    h.frames(10);
    auto d = h.control(0, 8, setup(0x80, 6, 0x0100, 0, 18), {}, 18);
    require(d.data.size() == 18 && d.data[8] == 0x5e && d.data[10] == 0x01 && d.data[11] == 0x05 && d.data[14] == 1 &&
            d.data[15] == 2, "Microsoft's 0501h with maker and product strings");
    require(h.control(0, 8, setup(0, 5, 6, 0, 0)).status_code == 0, "SET_ADDRESS");
    d = h.control(6, 8, setup(0x80, 6, 0x0302, 0x0409, 255), {}, 255);
    require(d.data.size() == 52 && d.data[2] == 'K' && d.data[4] == 'a', "product string: Karaoke Microphone Module");
    d = h.control(6, 8, setup(0x80, 6, 0x0200, 0, 80), {}, 80);
    require(d.data.size() == 27 && d.data[14] == 0x79 && d.data[15] == 1 && d.data[20] == 0x81 && d.data[22] == 96,
            "one class-79h interface, isochronous IN 81h, 96 bytes");
    require(h.control(6, 8, setup(0, 9, 1, 0, 0)).status_code == 0, "SET_CONFIGURATION");
    require(h.control(6, 8, setup(0x41, 0x0b, 1, 0, 0)).status_code == 0, "an unknown zero-length vendor request is acknowledged");
    require(h.control(6, 8, setup(0x41, 3, 0x0101, 0, 0)).status_code == 0 && mic.rate() == 11025,
            "the Communicator's rate request");
    require(h.control(6, 8, setup(0x41, 3, 0x0107, 0, 0)).status_code == 0 && mic.rate() == 48000,
            "rate index 7, Karaoke Revolution's: 48 kHz");
    const auto iso = [&](u32 buffer, u32 packet) {
        const u32 dummy = h.alloc(32), at = (h.alloc(64) + 31) & ~31u;
        h.w32(at, (not_accessed << 28) | (0u << 24) | ((h.hc.frame_number + 1) & 0xffff));
        h.w32(at + 4, buffer & ~0xfffu);
        h.w32(at + 8, dummy);
        h.w32(at + 12, buffer + packet - 1);
        h.w32(at + 16, 0xe000u | (buffer & 0xfff));
        const u32 list = h.ed(6, 1, 96, at, dummy);
        h.w32(list, h.r32(list) | (1u << 15) | (2u << 11));
        for (u32 n = 0; n < 32; ++n) h.w32(hcca + n * 4, list);
        return at;
    };
    h.alloc(4096);
    const u32 buffer = (h.alloc(8192) + 4095) & ~4095u;
    std::vector<f32> sung(160, 0.25f);
    mic.mic.push(sung.data(), 160);
    mic.frame_boundary(false);
    u32 td = iso(buffer, 96);
    h.frames(1);
    require((h.r32(td) >> 28) == 0 && (h.r32(td + 16) & 0x7ff) == 96, "a 1 ms packet of 48 samples");
    require(i16(h.ram[buffer] | h.ram[buffer + 1] << 8) < 1000 && i16(h.ram[buffer + 94] | h.ram[buffer + 95] << 8) > 7500,
            "the host's samples, as 16-bit PCM, faded in");
    // A packet that crosses from BP0's page into BE's, a page below it (Karaoke Revolution's 7680-byte ring does,
    // once a lap): its 48 bytes at BP0's page's end, the rest from the start of BE's page.
    {
        const u32 base = (h.alloc(0x5000) + 0xfff) & ~0xfffu, high = base + 0x2000;
        const u32 dummy = h.alloc(32), at = (h.alloc(64) + 31) & ~31u;
        h.w32(at, (not_accessed << 28) | (0u << 24) | ((h.hc.frame_number + 1) & 0xffff));
        h.w32(at + 4, high);
        h.w32(at + 8, dummy);
        h.w32(at + 12, base + 0x2f);
        h.w32(at + 16, 0xe000u | 0xfd0);
        const u32 list = h.ed(6, 1, 96, at, dummy);
        h.w32(list, h.r32(list) | (1u << 15) | (2u << 11));
        for (u32 n = 0; n < 32; ++n) h.w32(hcca + n * 4, list);
        h.frames(1);
        const auto sample_at = [&](u32 a) { return i16(h.ram[a] | h.ram[a + 1] << 8); };
        require((h.r32(at + 16) & 0xffff) == 96, "the crossing packet: no error, 96 bytes");
        require(sample_at(high + 0xfd0) > 7500 && sample_at(high + 0xffe) > 7500 && sample_at(base) > 7500 &&
                    sample_at(base + 0x2e) > 7500, "its samples on both sides of the crossing");
        require(sample_at(high + 0xfce) == 0 && sample_at(base + 0x30) == 0 && sample_at(high + 0x1000) == 0,
                "and nothing outside them");
    }
    td = iso(buffer, 16);
    h.frames(1);
    require((h.r32(td + 16) & 0x7ff) == 16 && mic.rate() == 8000, "a 16-byte packet: the title opened it at 8 kHz");
}

// A real Steel Battalion controller on the host feeding the emulated one (host_usb_steel_battalion's path, without
// the hardware): its reports are what the game reads on endpoint 2 and by GET_REPORT, the panel sees its switches,
// tuner and gear lever, the bound controls' presses are added, and the game's lamp reports come out for it.
void steel_battalion_passthrough() {
    using sbc = XBOX::USB::steel_battalion;
    host h;
    USB::hub internal{0x045e, 0x0287, 4, 0, false};
    sbc pad{0};
    h.hc.attach(0, &internal);
    internal.attach(3, &pad);
    h.start();
    h.reg(0x54, 0x10);
    h.frames(10);
    require(h.control(0, 8, setup(0, 5, 1, 0, 0)).status_code == 0, "hub SET_ADDRESS");
    require(h.control(1, 8, setup(0, 9, 1, 0, 0)).status_code == 0, "hub SET_CONFIGURATION");
    for (u16 port = 1; port <= 4; ++port)
        require(h.control(1, 8, setup(0x23, 3, 8, port, 0)).status_code == 0, "SET_FEATURE(PORT_POWER)");
    require(h.control(1, 8, setup(0x23, 3, 4, 3, 0)).status_code == 0, "SET_FEATURE(PORT_RESET)");
    h.frames(10);
    require(h.control(0, 8, setup(0, 5, 3, 0, 0)).status_code == 0, "controller SET_ADDRESS");
    require(h.control(3, 8, setup(0, 9, 1, 0, 0)).status_code == 0, "controller SET_CONFIGURATION");
    auto &c = pad.hid.controller;
    h.reg(0x04, h.reg(0x04) | 0x20); // bulk list: the interrupt endpoints read and written as bulk transfers
    require(c.report_link && c.report_link == pad.link, "the device's link is published for the frontend");
    device_report_link &link = *c.report_link;

    // A report as the controller would send it: eject (byte 2 bit 3), comm 5 (byte 6 bit 0), the filter control
    // and VT-location switches on (byte 6 bits 2 and 6), aiming lever right and up, rotation lever half left,
    // the accelerator half down, the tuner at 9 and the gear lever in third.
    std::array<u8, 26> real{};
    real[1] = 26;
    real[2] = 0x08;
    real[6] = 0x01 | 0x04 | 0x40;
    real[8] = 0xff; real[9] = 0xff;   // aim X right
    real[10] = 0x00; real[11] = 0x10; // aim Y near the top
    real[12] = 0x00; real[13] = 0xc0; // rotation -16384
    real[22] = 0x00; real[23] = 0x80; // right pedal half down
    real[24] = 9;
    real[25] = 3;
    require(host_usb::check_steel_battalion_report(real).empty(), "the frontend takes it as the documented report");
    link.post_input(real);
    std::array<u8, 26> seen{};
    require(link.input(seen) == 0, "nothing reaches the device until the frontend says a real one feeds it");
    link.set_live(true);
    pad.frame();
    auto d = h.control(3, 8, setup(0xa1, 1, 0x0100, 0, 26), {}, 26);
    require(d.data.size() == 26 && std::equal(d.data.begin(), d.data.end(), real.begin()),
            "GET_REPORT gives the real controller's report, byte for byte");
    d = h.bulk(3, 2, {}, 26);
    require(d.data_code == 0 && d.data.size() == 26 && std::equal(d.data.begin(), d.data.end(), real.begin()),
            "endpoint 2 IN gives the real controller's report");
    require(c.indicators[sbc::toggle_indicator] == 1 && c.indicators[sbc::toggle_indicator + 4] == 1 &&
            c.indicators[sbc::toggle_indicator + 1] == 0, "the panel sees the real switches");
    require(c.indicators[sbc::tuner_indicator] == 9 && c.indicators[sbc::gear_indicator] == 4,
            "the panel sees the real tuner and gear lever (third is 4: R, N, 1, 2, 3)");
    require(sbc::report_axis(real, sbc::aim_x) == 0xffff && sbc::report_axis(real, sbc::aim_y) == 0x1000 &&
            sbc::report_axis(real, sbc::rotation) == 16384 && sbc::report_axis(real, sbc::pedal_right) == 32896 &&
            sbc::report_button(real, 3) && sbc::report_button(real, 32) && !sbc::report_button(real, 33),
            "the panel decodes the real axes and buttons");

    // A bound control's press is added; the real controller's own bits stay.
    c.digital_buttons[6].state = 1; // start
    pad.frame();
    d = h.bulk(3, 2, {}, 26);
    require(d.data.size() == 26 && d.data[2] == (0x08 | 0x40) && d.data[6] == real[6] && d.data[25] == 3,
            "start from a bound control joins the real report");
    c.digital_buttons[6].state = 0;

    // The game's report as the frame latched it, whatever the controller sends later in the frame.
    pad.frame();
    pad.latch();
    real[25] = 0; // between gears
    real[2] = 0;
    link.post_input(real);
    d = h.control(3, 8, setup(0xa1, 1, 0x0100, 0, 26), {}, 26);
    require(d.data.size() == 26 && d.data[2] == 0x08 && d.data[25] == 3, "a latched frame keeps its report");
    pad.unlatch();
    pad.frame();
    require(c.indicators[sbc::gear_indicator] == 4, "between gears the lever stays in the gear it left");
    d = h.bulk(3, 2, {}, 26);
    require(d.data.size() == 26 && d.data[2] == 0 && d.data[25] == 0, "the game reads between gears as sent");

    // Lamps: the game's report goes out as it sent it, the latest once.
    std::vector<u8> lamps(22, 0);
    lamps[1] = 22;
    lamps[2] = 0xf0;  // cockpit hatch full
    lamps[17] = 0x70; // gear R at 7
    require(h.bulk(3, 1, lamps).data_code == 0, "the game's lamp report on endpoint 1 OUT");
    std::array<u8, 64> out{};
    u64 lamp_seen = 0;
    require(link.take_output(out, lamp_seen) == 22 && std::equal(lamps.begin(), lamps.end(), out.begin()),
            "the frontend takes the lamp report as the game sent it");
    require(link.take_output(out, lamp_seen) == 0, "and only once");
    require(c.indicators[5] == 15 && c.indicators[35] == 7, "the panel's lamps light too");
    lamps[2] = 0x0f;
    require(h.control(3, 8, setup(0x21, 9, 0x0200, 0, 22), lamps).status_code == 0, "SET_REPORT lights lamps");
    require(link.take_output(out, lamp_seen) == 22 && out[2] == 0x0f, "a SET_REPORT's lamps go out too");

    // Unplugged: the emulated controls take over, the switches, tuner and gear where the real ones left them.
    link.set_live(false);
    pad.frame();
    d = h.bulk(3, 2, {}, 26);
    require(d.data.size() == 26 && d.data[2] == 0 && d.data[6] == 0x44 && d.data[8] == 0x00 && d.data[9] == 0x80 &&
            d.data[24] == 9 && d.data[25] == 3, "without the real controller: centered levers, its switches kept");
    // A short report (an adapter that cuts it) fills in from the emulated controls.
    link.set_live(true);
    link.post_input(std::span<const u8>(real.data(), 8));
    pad.frame();
    d = h.control(3, 8, setup(0xa1, 1, 0x0100, 0, 26), {}, 26);
    require(d.data.size() == 26 && d.data[9] == 0x80 && d.data[25] == 3,
            "a short report's missing bytes are the device's");
    require(!host_usb::check_steel_battalion_report(std::span<const u8>(real.data(), 8)).empty(),
            "and the frontend says it is not as documented");
    // Power off: the real controller's lamps go dark.
    pad.bus_reset();
    require(link.take_output(out, lamp_seen) == 22 && out[1] == 22 &&
            std::all_of(out.begin() + 2, out.begin() + 22, [](u8 b) { return b == 0; }),
            "a reset darkens the real lamps");
    require(host_usb::hex_bytes(std::span<const u8>(real.data(), 3)) == "00 1a 00", "raw logging's hex");
}

int main() {
    root_hub();
    gamepad_reports();
    done_queue();
    memory_units();
    light_gun();
    communicator();
    steel_battalion();
    steel_battalion_passthrough();
    karaoke_microphone();
    std::puts("usb: all checks passed");
    return 0;
}
