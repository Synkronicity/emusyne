#include "xbox360_controller.h"
#include "helpers/report_unmodelled.h"
#include "system/xbox360/xbox360_bus.h"
#include <algorithm>
#include <cstdio>

// Sources (documentation only): descriptor dumps of a genuine controller, firmware 0x0114 (the
// USBPcap capture in partsnotincluded.com's "Understanding the Xbox 360 Wired Controller's USB
// Data"; DJm00n's USBTreeView dump, gist a6bbcb810879daa9354dee4a02a6b34e), matching byte for byte;
// the report and message formats from free60's GamePad page, tattiebogle's UsbInfo, xboxdrv's
// PROTOCOL and Linux's xpad driver; the console's own requests from Brandon Wilson's analyzer log of
// a console and a licensed pad (brandonw.net/360bridge).
namespace XBOX360::USB {
namespace {
using ::USB::handshake;
using ::USB::setup_packet;

constexpr u8 device_descriptor[18]{
    0x12, 0x01, 0x00, 0x02, // USB 2.00
    0xff, 0xff, 0xff, 0x08, // vendor class, endpoint 0 of 8 bytes
    0x5e, 0x04, 0x8e, 0x02, 0x14, 0x01, // Microsoft, Controller 028Eh, firmware 1.14
    0x01, 0x02, 0x03, 0x01};
// Four interfaces: the pad (FFh/5Dh/01h), the headset and expansion port (FFh/5Dh/03h), a third
// (FFh/5Dh/02h) and the security method (FFh/FDh/13h). The 21h descriptors name each interface's
// endpoints; the 41h one the security method's version.
constexpr u8 configuration_descriptor[153]{
    0x09, 0x02, 0x99, 0x00, 0x04, 0x01, 0x00, 0xa0, 0xfa,
    0x09, 0x04, 0x00, 0x00, 0x02, 0xff, 0x5d, 0x01, 0x00,
    0x11, 0x21, 0x00, 0x01, 0x01, 0x25, 0x81, 0x14, 0x00, 0x00, 0x00, 0x00, 0x13, 0x01, 0x08, 0x00, 0x00,
    0x07, 0x05, 0x81, 0x03, 0x20, 0x00, 0x04,
    0x07, 0x05, 0x01, 0x03, 0x20, 0x00, 0x08,
    0x09, 0x04, 0x01, 0x00, 0x04, 0xff, 0x5d, 0x03, 0x00,
    0x1b, 0x21, 0x00, 0x01, 0x01, 0x01, 0x82, 0x40, 0x01, 0x02, 0x20, 0x16, 0x83, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x16, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x07, 0x05, 0x82, 0x03, 0x20, 0x00, 0x02,
    0x07, 0x05, 0x02, 0x03, 0x20, 0x00, 0x04,
    0x07, 0x05, 0x83, 0x03, 0x20, 0x00, 0x40,
    0x07, 0x05, 0x03, 0x03, 0x20, 0x00, 0x10,
    0x09, 0x04, 0x02, 0x00, 0x01, 0xff, 0x5d, 0x02, 0x00,
    0x09, 0x21, 0x00, 0x01, 0x01, 0x22, 0x84, 0x07, 0x00,
    0x07, 0x05, 0x84, 0x03, 0x20, 0x00, 0x10,
    0x09, 0x04, 0x03, 0x00, 0x00, 0xff, 0xfd, 0x13, 0x04,
    0x06, 0x41, 0x00, 0x01, 0x01, 0x03};
static_assert(sizeof configuration_descriptor == 0x99);

template<size_t N> constexpr auto utf16_string(const char16_t (&text)[N]) {
    std::array<u8, 2 * N> out{};
    out[0] = static_cast<u8>(2 * N); // N counts the terminator: 2 + 2 * (N - 1)
    out[1] = 0x03;
    for (size_t i = 0; i + 1 < N; ++i) {
        out[2 + 2 * i] = static_cast<u8>(text[i]);
        out[3 + 2 * i] = static_cast<u8>(text[i] >> 8);
    }
    return out;
}
constexpr u8 languages[4]{0x04, 0x03, 0x09, 0x04}; // US English
constexpr auto manufacturer = utf16_string(u"©Microsoft Corporation");
constexpr auto product = utf16_string(u"Controller");
// The security method's string, as the console reads it (178 bytes, B2h 03h first).
constexpr auto security_method =
    utf16_string(u"Xbox Security Method 3, Version 1.00, © 2005 Microsoft Corporation. All rights reserved.");
static_assert(security_method.size() == 0xb2);

constexpr u8 PAD_IN = 1, PAD_OUT = 1;
}

void gamepad::bus_reset() {
    device::bus_reset();
    reported = false;
    status.clear();
    led = 0;
    rumble = {};
}

bool gamepad::configure(u8 value) {
    if (value > 1) return false;
    status.clear();
    reported = false;
    if (value) {
        // What the pad sends of its own once configured, before its first input report: its LED
        // state (all blinking, unassigned), 02 03 00, its rumble status (03: enabled) and its
        // headset status (00: none plugged in).
        status = {{0x01, 0x03, 0x0e}, {0x02, 0x03, 0x00}, {0x03, 0x03, 0x03}, {0x08, 0x03, 0x00}};
    }
    return true;
}

// Report: 00h, its length 14h, the d-pad, START, BACK and the stick clicks (byte 2, from bit 0),
// LB, RB, the Guide button, an unused bit, A, B, X and Y (byte 3), the triggers 0-255, then the
// sticks' X and Y as signed 16-bit little-endian values, right and up positive.
std::array<u8, gamepad::report_size> gamepad::controls() const {
    std::array<u8, report_size> r{};
    r[1] = report_size;
    const auto held = [&](size_t n) { return n < buttons.size() && buttons[n] && buttons[n]->state; };
    const auto axis = [&](size_t n, u32 neutral) { return n < axes.size() && axes[n] ? axes[n]->value : neutral; };
    for (u32 bit = 0; bit < 8; ++bit)
        if (held(bit)) r[2] |= static_cast<u8>(1u << bit);
    static constexpr u8 byte3_bits[7]{0, 1, 2, 4, 5, 6, 7}; // LB RB Guide, A B X Y
    for (u32 n = 0; n < 7; ++n)
        if (held(8 + n)) r[3] |= static_cast<u8>(1u << byte3_bits[n]);
    r[4] = static_cast<u8>(std::min<u32>(axis(4, 0), 65535) >> 8);
    r[5] = static_cast<u8>(std::min<u32>(axis(5, 0), 65535) >> 8);
    const auto put = [&](u32 at, i32 value) {
        value = std::clamp(value, -32768, 32767);
        r[at] = static_cast<u8>(value);
        r[at + 1] = static_cast<u8>(static_cast<u32>(value) >> 8);
    };
    put(6, static_cast<i32>(axis(0, 32768)) - 32768);
    put(8, 32768 - static_cast<i32>(axis(1, 32768)));
    put(10, static_cast<i32>(axis(2, 32768)) - 32768);
    put(12, 32768 - static_cast<i32>(axis(3, 32768)));
    return r;
}

std::span<const u8> gamepad::descriptor(u8 type, u8 index) const {
    switch (type) {
        case 1: return device_descriptor;
        case 2: return configuration_descriptor;
        case 3:
            switch (index) {
                case 0: return languages;
                case 1: return manufacturer;
                case 2: return product;
                case 3: return serial;
                case 4: return security_method;
                default: break;
            }
            break;
        default: break;
    }
    report_unmodelled("xbox360 controller", "GET_DESCRIPTOR of a type or string it has none of (stalled), by type << 8 | index",
                      static_cast<u64>(type) << 8 | index);
    return {};
}

// The security method (interface 3, Xbox Security Method 3): the identification block, which the
// console reads in the clear (C1h 81h, wValue 5B17h): a 5-byte header 49 4B 00 00 17, 23 bytes,
// then their XOR (oct0xor's XSM3 write-up; the 1888 kernel checks the header against its own copy
// and the XOR, 0x800A7810). The 23 bytes: the controller's 11-byte identity, 00 00 80, its
// category (02: the kernel's protocol 3 table entry), the USB vendor and product IDs, then 03 00 01
// 01, as a genuine 045E:028E sent them in that write-up. The challenge rounds after it are not
// answered: the kernel's check of them is hooked (xbox360_patches.h, "controller security"). The other
// class and vendor requests are reported and stalled.
bool gamepad::request(const setup_packet &setup, std::span<const u8>, std::vector<u8> &reply) {
    if (setup.request_type == 0xc1 && setup.request == 0x81 && setup.value == 0x5b17 && (setup.index & 0xff) == 3) {
        reply = {0x49, 0x4b, 0x00, 0x00, 0x17};
        reply.insert(reply.end(), identity.begin(), identity.end());
        reply.insert(reply.end(), {0x00, 0x00, 0x80, 0x02, 0x5e, 0x04, 0x8e, 0x02, 0x03, 0x00, 0x01, 0x01});
        u8 x = 0;
        for (size_t i = 5; i < reply.size(); ++i) x ^= reply[i];
        reply.push_back(x);
        return true;
    }
    report_unmodelled("xbox360 controller", "a class or vendor control request, stalled, by bmRequestType << 8 | bRequest",
                      static_cast<u64>(setup.request_type) << 8 | setup.request);
    std::fprintf(stderr, "[xbox360 controller] request %02x %02x value %04x index %04x length %u: stalled\n",
                 setup.request_type, setup.request, setup.value, setup.index, setup.length);
    return false;
}

// Endpoint 1 IN: a status message the pad has queued, else the input report when it differs from
// the last one sent (and the first after configuration), else NAK. The other interfaces' IN
// endpoints have nothing to send (no headset, no plug-in module).
handshake gamepad::data_in(u8 endpoint, std::span<u8> data, u32 &count) {
    count = 0;
    if (!configuration) return handshake::stall;
    if (endpoint != PAD_IN) {
        if (endpoint > 4) report_unmodelled("xbox360 controller", "an IN token to an endpoint it lacks, by endpoint", endpoint);
        return handshake::nak;
    }
    if (!status.empty()) {
        const auto message = status.front();
        status.erase(status.begin());
        count = static_cast<u32>(std::min<size_t>(message.size(), data.size()));
        std::copy_n(message.begin(), count, data.begin());
        return handshake::ack;
    }
    const auto now = controls();
    if (reported && now == last) return handshake::nak;
    last = now;
    reported = true;
    count = static_cast<u32>(std::min<size_t>(report_size, data.size()));
    std::copy_n(now.begin(), count, data.begin());
    return handshake::ack;
}

// Endpoint 1 OUT: 01 03 nn sets the LED pattern (echoed back as 01 03 nn), 00 08 00 ll rr the
// rumble motors. The other interfaces' OUT endpoints are reported.
handshake gamepad::data_out(u8 endpoint, std::span<const u8> data) {
    if (!configuration) return handshake::stall;
    if (endpoint != PAD_OUT) {
        report_unmodelled("xbox360 controller", "data to the headset or expansion port's endpoints (dropped), by endpoint", endpoint);
        return handshake::ack;
    }
    if (data.size() >= 3 && data[0] == 0x01 && data[1] == 0x03) {
        led = data[2];
        status.push_back({0x01, 0x03, led});
        std::fprintf(stderr, "[xbox360 controller] LED pattern %02x\n", led);
        return handshake::ack;
    }
    if (data.size() >= 5 && data[0] == 0x00 && data[1] == 0x08) {
        rumble = {data[3], data[4]};
        return handshake::ack;
    }
    report_unmodelled("xbox360 controller", "a pad message it does not know (dropped), by its first two bytes",
                      data.size() >= 2 ? static_cast<u64>(data[0]) << 8 | data[1] : 0xffff);
    return handshake::ack;
}

controller::controller(u32 instance) {
    hid.init(HID_CONTROLLER, false, false, true, true);
    std::snprintf(hid.controller.name, sizeof hid.controller.name, "Xbox 360 Controller");
    hid.id = instance;
    auto *controls = &hid.controller;
    pio_new_button(controls, "up", DBCID_co_up);
    pio_new_button(controls, "down", DBCID_co_down);
    pio_new_button(controls, "left", DBCID_co_left);
    pio_new_button(controls, "right", DBCID_co_right);
    pio_new_button(controls, "start", DBCID_co_start);
    pio_new_button(controls, "back", DBCID_co_select);
    pio_new_button(controls, "left_stick", DBCID_co_stick_left);
    pio_new_button(controls, "right_stick", DBCID_co_stick_right);
    pio_new_button(controls, "left_bumper", DBCID_co_shoulder_left);
    pio_new_button(controls, "right_bumper", DBCID_co_shoulder_right);
    pio_new_button(controls, "guide", DBCID_co_fire1);
    pio_new_button(controls, "a", DBCID_co_face_south);
    pio_new_button(controls, "b", DBCID_co_face_east);
    pio_new_button(controls, "x", DBCID_co_face_west);
    pio_new_button(controls, "y", DBCID_co_face_north);
    for (const char *name : {"left_stick_x", "left_stick_y", "right_stick_x", "right_stick_y", "left_trigger", "right_trigger"}) {
        auto &axis = controls->analog_axes.emplace_back();
        std::snprintf(axis.name, sizeof axis.name, "%s", name);
        axis.id = static_cast<u32>(controls->analog_axes.size() - 1);
        axis.max = 65535;
        axis.neutral = axis.id < 4 ? 32768 : 0;
        axis.value = axis.physical_value = axis.virtual_value = axis.neutral;
    }
    pio_bind_buttons(*controls, pad.buttons, {"up", "down", "left", "right", "start", "back", "left_stick", "right_stick",
                                     "left_bumper", "right_bumper", "guide", "a", "b", "x", "y"});
    for (auto &axis : controls->analog_axes) pad.axes.push_back(&axis);
    // The serial (string 3): seven hex digits, each controller its own. This one is made from the
    // instance; no source gives a scheme.
    char digits[8];
    std::snprintf(digits, sizeof digits, "%07X", static_cast<unsigned>((0x0360000u + instance * 0x9e3779u) & 0xfffffffu));
    // The security method's 11-byte identity, the same way.
    for (u32 i = 0; i < pad.identity.size(); ++i)
        pad.identity[i] = static_cast<u8>((instance + 1) * 0x9du + i * 0x3bu + 0x5a);
    pad.serial.assign(2 + 2 * 7, 0);
    pad.serial[0] = 2 + 2 * 7;
    pad.serial[1] = 0x03;
    for (u32 i = 0; i < 7; ++i) pad.serial[2 + 2 * i] = static_cast<u8>(digits[i]);
}

// Where each connector is wired. No source gives it (free60 says only: two front ports and one
// rear); three root ports of the first OHCI controller (it has four) are taken until something says
// otherwise, chosen by the players they become. The 17559 kernel numbers the players as it finds the
// controllers that are there at power-on: on one OHCI controller its root ports one after another,
// but the two OHCI controllers side by side, whichever is done first. With the ports spread over
// both, the first of three controllers was player 1 on one computer and not on another. Of the root
// ports 0 to 2 it takes 2 first, then 0, then 1 (seen in each of four starts with all three
// connected; why in that order is not known).
void wire_controller_ports(XBOX360::core &board) {
    static constexpr std::array<std::pair<u8, u8>, 3> wiring{{{0, 2}, {0, 0}, {0, 1}}};
    for (u32 n = 0; n < board.controller_ports.size(); ++n)
        board.controller_ports[n] = {&board, wiring[n].first, wiring[n].second, nullptr};
}

namespace {
// The tag that marks an endpoint binding as this controller's.
struct endpoint_tag {};
constexpr endpoint_tag usb_operations{};
bool attach(void *object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<controller_port *>(object);
    auto *plugged = static_cast<controller *>(endpoint.object);
    if (!port || !port->board || !plugged || endpoint.operations != &usb_operations || port->plugged) return false;
    auto &host = port->board->ohci[port->ohci];
    if (host.ports[port->root_port].device) return false;
    host.attach(port->root_port, &plugged->pad);
    plugged->hid.connected = plugged->hid.enabled = true;
    port->plugged = plugged;
    port->board->ohci_interrupt(port->ohci);
    return true;
}

void detach(void *object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<controller_port *>(object);
    auto *plugged = static_cast<controller *>(endpoint.object);
    if (!port || !port->board || !plugged || port->plugged != plugged) return;
    port->board->ohci[port->ohci].attach(port->root_port, nullptr);
    plugged->hid.connected = plugged->hid.enabled = false;
    port->plugged = nullptr;
    port->board->ohci_interrupt(port->ohci);
}
}

attachment_port_binding bind_controller_port(void *console, catalog_id port_id) {
    static constexpr attachment_port_operations operations{.attach = attach, .detach = detach};
    auto *board = static_cast<XBOX360::core *>(console);
    for (u32 n = 0; n < board->controller_ports.size(); ++n)
        if (port_id.value == XBOX360::core::controller_port_ids[n])
            return {.object = &board->controller_ports[n], .operations = &operations};
    return {};
}

namespace DEVICE {
void *create_controller(void *, device_instance_id instance_id) { return new controller(static_cast<u32>(instance_id)); }

void release_controller(void *, void *device) { delete static_cast<controller *>(device); }

void power_on_controller(void *device) {
    auto &pad_device = *static_cast<controller *>(device);
    pad_device.hid.enabled = pad_device.hid.connected;
}

void power_off_controller(void *device) {
    auto &pad_device = *static_cast<controller *>(device);
    pad_device.pad.bus_reset();
    pad_device.hid.enabled = false;
}

attachment_endpoint_binding bind_controller_endpoint(void *device) { return {.object = device, .operations = &usb_operations}; }

void *bind_controller_hid(void *device) { return &static_cast<controller *>(device)->hid; }
}
}
