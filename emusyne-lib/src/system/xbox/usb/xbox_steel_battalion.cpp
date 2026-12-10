#include "xbox_steel_battalion.h"
#include <algorithm>
#include <cstdio>

namespace XBOX::USB {
namespace {
// As the controller gives them: USB 1.1, an 8-byte control pipe, release 1.00, no strings.
constexpr u8 device_descriptor[18]{
    18, 1, 0x10, 0x01,
    0, 0, 0, 8,
    0x7b, 0x0a, 0x00, 0xd0, 0x00, 0x01, // Capcom, Steel Battalion D000h, 1.00
    0, 0, 0, 1};
// One configuration, bus powered, 500 mA; the XID interface with its input on endpoint 2 IN and its lamps on
// endpoint 1 OUT (the reverse of a gamepad's), 32 bytes every 4 ms.
constexpr u8 configuration_descriptor[32]{
    9, 2, 32, 0, 1, 1, 0, 0x80, 0xfa,
    9, 4, 0, 0, 2, 0x58, 0x42, 0, 0,
    7, 5, 0x82, 3, 32, 0, 4,
    7, 5, 0x01, 3, 32, 0, 4};
// XID 1.00, type 80h (the Steel Battalion controller's own), subtype 01h, 26-byte input and 22-byte output reports.
constexpr u8 xid_descriptor[16]{0x10, 0x42, 0x00, 0x01, 0x80, 0x01, 26, 22, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
constexpr const char *button_names[steel_battalion::button_count]{
    "main_weapon", "fire", "lock_on", "eject", "cockpit_hatch", "ignition", "start", "open_close", "map_zoom",
    "mode_select", "sub_monitor", "zoom_in", "zoom_out", "fss", "manipulator", "line_color", "washing",
    "extinguisher", "chaff", "tank_detach", "override", "night_scope", "f1", "f2", "f3", "weapon_main",
    "weapon_sub", "magazine_change", "comm_1", "comm_2", "comm_3", "comm_4", "comm_5", "sight_change",
    "filter_control", "oxygen_supply", "fuel_flow_rate", "buffer_material", "vt_location",
    "tuner_left", "tuner_right", "gear_down", "gear_up"};
constexpr const char *axis_names[steel_battalion::axis_count]{
    "aim_x", "aim_y", "rotation", "sight_x", "sight_y", "pedal_left", "pedal_middle", "pedal_right", "tuner", "gear"};
}

steel_battalion::steel_battalion(u32 instance) {
    hid.init(HID_CONTROLLER, false, false, true, true);
    hid.id = instance;
    auto &c = hid.controller;
    std::snprintf(c.name, sizeof c.name, "Steel Battalion Controller");
    for (const char *name : button_names) pio_new_button(&c, name, JK_NONE);
    for (u32 n = 0; n < axis_count; ++n) {
        auto &axis = c.analog_axes.emplace_back();
        std::snprintf(axis.name, sizeof axis.name, "%s", axis_names[n]);
        axis.id = n;
        axis.max = n == tuner_axis ? 15 : n == gear_axis ? 6 : 65535;
        axis.neutral = n == gear_axis ? 1 : n <= sight_y ? 32768 : 0;
        axis.value = axis.physical_value = axis.virtual_value = axis.neutral;
    }
    c.indicators.assign(indicator_count, 0);
    c.indicators[gear_indicator] = gear;
    c.report_link = link;
}

void steel_battalion::frame() {
    auto &c = hid.controller;
    const auto pressed = [&](u32 n) {
        const u32 now = c.digital_buttons[n].state;
        const bool edge = now && !held[n];
        held[n] = now;
        return edge;
    };
    for (u32 t = 0; t < toggles; ++t)
        if (pressed(momentary_buttons + t)) switched[t] = !switched[t];
    if (pressed(tuner_left)) tuner = (tuner + 15) & 15;
    if (pressed(tuner_right)) tuner = (tuner + 1) & 15;
    if (pressed(gear_down) && gear > 0) --gear;
    if (pressed(gear_up) && gear < 6) ++gear;
    // A host axis or input bound to the tuner or the gear lever sets it outright when it moves (its axis's
    // physical value, in the axis's own units).
    const auto follow = [&](u32 axis, u32 seen, u8 &position, u32 limit) {
        const u32 now = c.analog_axes[axis].physical_value;
        if (now == host_seen[seen]) return;
        host_seen[seen] = now;
        position = static_cast<u8>(std::min(now, limit));
    };
    follow(tuner_axis, 0, tuner, 15);
    follow(gear_axis, 1, gear, 6);
    // A panel sets the tuner or the gear lever outright: its axis's on-screen value, when that changes.
    const auto take = [&](u32 axis, u32 seen, u8 &position, u32 limit) {
        const auto &a = c.analog_axes[axis];
        if (!a.virtual_active) { panel_seen[seen] = ~0u; return; }
        if (a.virtual_value == panel_seen[seen]) return;
        panel_seen[seen] = a.virtual_value;
        position = static_cast<u8>(std::min(a.virtual_value, limit));
    };
    take(tuner_axis, 0, tuner, 15);
    take(gear_axis, 1, gear, 6);
    // A real controller's switches, tuner and gear lever are where it has them; they stay there if it goes.
    std::array<u8, report_size> real{};
    if (link->input(real) >= report_size) {
        for (u32 t = 0; t < toggles; ++t) switched[t] = report_button(real, momentary_buttons + t);
        tuner = static_cast<u8>(report_axis(real, tuner_axis));
        if (const u32 g = report_axis(real, gear_axis); g != gear_between) gear = static_cast<u8>(g);
    }
    for (u32 t = 0; t < toggles; ++t) c.indicators[toggle_indicator + t] = switched[t];
    c.indicators[tuner_indicator] = tuner;
    c.indicators[gear_indicator] = gear;
}

// Report: 0, its length, the 39 buttons and switches as bits from byte 2 bit 0, the aiming lever's X and Y as
// unsigned 16-bit values (0 the left and top), the rotation lever and the sight-change stick signed (negative left
// and up), the pedals unsigned (0 released), the tuner's detent (0 at nine o'clock, clockwise) and the gear lever
// signed (R -2, N -1, then 1-5).
std::array<u8, steel_battalion::report_size> steel_battalion::controls() const {
    std::array<u8, report_size> r{};
    r[1] = report_size;
    const auto &c = hid.controller;
    const auto set = [&](u32 bit) { r[2 + bit / 8] |= static_cast<u8>(1u << (bit & 7)); };
    for (u32 n = 0; n < momentary_buttons; ++n)
        if (n < c.digital_buttons.size() && c.digital_buttons[n].state) set(n);
    for (u32 t = 0; t < toggles; ++t)
        if (switched[t]) set(momentary_buttons + t);
    const auto axis = [&](u32 n) { return n < c.analog_axes.size() ? c.analog_axes[n].value : 0u; };
    const auto put = [&](u32 at, u32 value) {
        r[at] = static_cast<u8>(value);
        r[at + 1] = static_cast<u8>(value >> 8);
    };
    put(8, std::min<u32>(axis(aim_x), 65535));
    put(10, std::min<u32>(axis(aim_y), 65535));
    for (u32 n : {rotation, sight_x, sight_y})
        put(12 + 2 * (n - rotation), static_cast<u16>(static_cast<i16>(std::clamp<i32>(static_cast<i32>(axis(n)) - 32768, -32767, 32767))));
    for (u32 n : {pedal_left, pedal_middle, pedal_right})
        put(18 + 2 * (n - pedal_left), std::min<u32>(axis(n), 65535) * 0xff00u / 65535u);
    r[24] = tuner;
    r[25] = static_cast<u8>(gear == 0 ? 0xfe : gear == 1 ? 0xff : gear - 1);
    // A real controller's report as it gave it (the bytes it gave), with the bound controls' and panel's presses.
    std::array<u8, report_size> real{};
    if (const u32 size = link->input(real)) {
        std::copy_n(real.begin(), std::min(size, report_size), r.begin());
        for (u32 n = 0; n < momentary_buttons; ++n)
            if (n < c.digital_buttons.size() && c.digital_buttons[n].state) set(n);
    }
    return r;
}

bool steel_battalion::report_button(std::span<const u8> report, u32 button) {
    const u32 at = 2 + button / 8;
    return button < momentary_buttons + toggles && at < report.size() && (report[at] >> (button & 7) & 1);
}

// The report's fields back into the axes' units, as controls() makes them.
u32 steel_battalion::report_axis(std::span<const u8> report, u32 axis) {
    if (report.size() < report_size) return axis == gear_axis ? gear_between : 0;
    const auto word = [&](u32 at) { return static_cast<u32>(report[at] | report[at + 1] << 8); };
    switch (axis) {
    case aim_x: case aim_y: return word(8 + 2 * (axis - aim_x));
    case rotation: case sight_x: case sight_y:
        return static_cast<u32>(std::clamp<i32>(static_cast<i16>(word(12 + 2 * (axis - rotation))) + 32768, 0, 65535));
    case pedal_left: case pedal_middle: case pedal_right:
        return std::min<u32>(word(18 + 2 * (axis - pedal_left)) * 65535u / 0xff00u, 65535);
    case tuner_axis: return report[24] & 15u;
    case gear_axis: {
        // R -2, N -1, first to fifth 1-5; 0 between gears.
        const u8 g = report[25];
        return g == 0xfe ? 0 : g == 0xff ? 1 : g >= 1 && g <= 5 ? g + 1u : gear_between;
    }
    default: return 0;
    }
}

void steel_battalion::bus_reset() {
    device::bus_reset();
    reported = false;
    std::fill_n(hid.controller.indicators.begin(), std::min<size_t>(42, hid.controller.indicators.size()), 0);
    // A real controller's lamps go out with the emulated ones.
    std::array<u8, lamp_report_size> dark{0, lamp_report_size};
    link->post_output(dark);
}

bool steel_battalion::configure(u8 value) {
    reported = false;
    return value <= 1;
}

std::span<const u8> steel_battalion::descriptor(u8 type, u8) const {
    if (type == 1) return device_descriptor;
    if (type == 2) return configuration_descriptor;
    return {};
}

// Output report: 0, its length (16h), then a 4-bit brightness for each lamp, two to a byte, the even-numbered lamp
// in the low nibble.
void steel_battalion::set_lamps(std::span<const u8> data) {
    link->post_output(data);
    auto &lamps = hid.controller.indicators;
    for (u32 k = 4; k < 42 && k / 2 < data.size(); ++k)
        lamps[k] = (k & 1) ? data[k / 2] >> 4 : data[k / 2] & 15;
}

bool steel_battalion::request(const ::USB::setup_packet &s, std::span<const u8> data, std::vector<u8> &reply) {
    const auto give = [&](std::span<const u8> bytes) {
        reply.assign(bytes.begin(), bytes.end());
        return true;
    };
    // XID requests to the interface: the XID descriptor and which report bits the device drives.
    if (s.request_type == 0xc1 && s.request == 0x06 && s.value == 0x4200) return give(xid_descriptor);
    if (s.request_type == 0xc1 && s.request == 0x01 && (s.value == 0x0100 || s.value == 0x0200)) {
        const u8 size = s.value == 0x0100 ? report_size : 22;
        std::vector<u8> capabilities(size, 0xff);
        capabilities[0] = 0;
        capabilities[1] = size;
        return give(capabilities);
    }
    if (s.request_type == 0xa1 && s.request == 0x01 && s.value == 0x0100) {
        const auto now = report();
        return give(now);
    }
    if (s.request_type == 0x21 && s.request == 0x09 && s.value == 0x0200) {
        set_lamps(data);
        return true;
    }
    return false;
}

// The input endpoint reports when the controls change, and after configuration.
::USB::handshake steel_battalion::data_in(u8 endpoint, std::span<u8> data, u32 &count) {
    if (endpoint != 2) return ::USB::handshake::stall;
    const auto now = report();
    if (reported && now == last) return ::USB::handshake::nak;
    last = now;
    reported = true;
    count = static_cast<u32>(std::min<size_t>(data.size(), report_size));
    std::copy_n(now.begin(), count, data.begin());
    return ::USB::handshake::ack;
}

::USB::handshake steel_battalion::data_out(u8 endpoint, std::span<const u8> data) {
    if (endpoint != 1) return ::USB::handshake::stall;
    set_lamps(data);
    return ::USB::handshake::ack;
}

namespace DEVICE {
void *create_steel_battalion(void *, device_instance_id instance_id) {
    return new steel_battalion(static_cast<u32>(instance_id));
}

void release_steel_battalion(void *, void *device) {
    delete static_cast<steel_battalion *>(device);
}

void power_on_steel_battalion(void *device) {
    auto &unit = *static_cast<steel_battalion *>(device);
    unit.hid.enabled = unit.hid.connected;
}

void power_off_steel_battalion(void *device) {
    auto &unit = *static_cast<steel_battalion *>(device);
    unit.bus_reset();
    unit.hid.enabled = false;
}

attachment_endpoint_binding bind_steel_battalion_endpoint(void *device) {
    return {.object = device, .operations = &steel_battalion_operations};
}

void *bind_steel_battalion_hid(void *device) {
    return &static_cast<steel_battalion *>(device)->hid;
}
}
}
