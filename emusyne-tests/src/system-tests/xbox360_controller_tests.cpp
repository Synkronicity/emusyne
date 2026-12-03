// The Xbox 360 wired controller as a USB device (system/xbox360/usb/xbox360_controller): its
// descriptors, its security method's identification block, its status messages and input report,
// and its LED message.
#include <cstdio>
#include <vector>

#include "system/xbox360/usb/xbox360_controller.h"

namespace {
int failures = 0;
void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

using ::USB::handshake;
using ::USB::token;

// A control transfer on endpoint 0: SETUP, the IN data stage in 8-byte packets, then the status stage.
bool control_in(::USB::device &d, u8 type, u8 request, u16 value, u16 index, u16 length, std::vector<u8> &out) {
    u8 setup[8]{type, request, static_cast<u8>(value), static_cast<u8>(value >> 8), static_cast<u8>(index),
                static_cast<u8>(index >> 8), static_cast<u8>(length), static_cast<u8>(length >> 8)};
    u32 count = 0;
    if (d.transaction(token::setup, 0, setup, count) != handshake::ack) return false;
    out.clear();
    for (;;) {
        u8 packet[8];
        if (d.transaction(token::in, 0, packet, count) != handshake::ack) return false;
        out.insert(out.end(), packet, packet + count);
        if (count < 8 || out.size() >= length) break;
    }
    return d.transaction(token::out, 0, {}, count) == handshake::ack;
}

bool control_out(::USB::device &d, u8 type, u8 request, u16 value, u16 index) {
    u8 setup[8]{type, request, static_cast<u8>(value), static_cast<u8>(value >> 8), static_cast<u8>(index),
                static_cast<u8>(index >> 8), 0, 0};
    u32 count = 0;
    if (d.transaction(token::setup, 0, setup, count) != handshake::ack) return false;
    u8 none[1];
    return d.transaction(token::in, 0, std::span<u8>(none, 0), count) == handshake::ack;
}

std::vector<u8> read_in(::USB::device &d, u8 endpoint, handshake &h) {
    u8 packet[32];
    u32 count = 0;
    h = d.transaction(token::in, endpoint, packet, count);
    return {packet, packet + count};
}
}

int main() {
    XBOX360::USB::controller pad(0);
    auto &d = pad.pad;
    d.bus_reset();
    std::vector<u8> v;

    check(control_in(d, 0x80, 6, 0x0100, 0, 18, v) && v.size() == 18, "the device descriptor, 18 bytes");
    check(v.size() == 18 && v[4] == 0xff && v[7] == 8 && v[8] == 0x5e && v[9] == 0x04 && v[10] == 0x8e && v[11] == 0x02,
          "vendor class, an 8-byte endpoint 0, Microsoft 028Eh");
    check(control_in(d, 0x80, 6, 0x0200, 0, 0x150, v) && v.size() == 153 && v[2] == 153 && v[4] == 4,
          "the configuration descriptor: 153 bytes, four interfaces");
    check(control_in(d, 0x80, 6, 0x0304, 0x0409, 0xb2, v) && v.size() == 0xb2 && v[0] == 0xb2 && v[1] == 3 && v[2] == 'X',
          "string 4, the security method, 178 bytes");
    check(control_in(d, 0x80, 6, 0x0303, 0x0409, 0xff, v) && v.size() == 16 && v[0] == 16, "string 3, a seven-digit serial");
    check(!control_in(d, 0x80, 6, 0x0305, 0x0409, 0xff, v), "a string it lacks stalls");

    handshake h{};
    read_in(d, 1, h);
    check(h == handshake::stall, "the pad's endpoint stalls before configuration");
    check(control_out(d, 0x00, 9, 1, 0), "SET_CONFIGURATION 1");

    // The identification block: header, 23 bytes, their XOR.
    check(control_in(d, 0xc1, 0x81, 0x5b17, 0x0103, 29, v) && v.size() == 29, "the identification block, 29 bytes");
    if (v.size() == 29) {
        check(v[0] == 0x49 && v[1] == 0x4b && v[2] == 0 && v[3] == 0 && v[4] == 0x17, "its header 49 4B 00 00 17");
        u8 x = 0;
        for (u32 i = 5; i < 28; ++i) x ^= v[i];
        check(v[28] == x, "its last byte the XOR of the 23");
        check(v[19] == 0x02 && v[20] == 0x5e && v[21] == 0x04 && v[22] == 0x8e && v[23] == 0x02, "category 2, then 045E:028E");
    }
    check(!control_in(d, 0xc1, 0x82, 0x0003, 0x0103, 0x22, v), "a challenge request stalls (not answered)");

    // After configuration: the status messages, then the input report once, then NAK until it changes.
    const std::vector<std::vector<u8>> statuses{{1, 3, 0x0e}, {2, 3, 0}, {3, 3, 3}, {8, 3, 0}};
    for (const auto &s : statuses) {
        const auto m = read_in(d, 1, h);
        check(h == handshake::ack && m == s, "a status message after configuration");
    }
    auto report = read_in(d, 1, h);
    check(h == handshake::ack && report.size() == 20 && report[0] == 0 && report[1] == 20, "the first input report, 20 bytes");
    read_in(d, 1, h);
    check(h == handshake::nak, "NAK while nothing changes");
    pad.hid.controller.digital_buttons[11].state = 1; // a
    report = read_in(d, 1, h);
    check(h == handshake::ack && report.size() == 20 && report[3] == 0x10, "A held: byte 3 bit 4");
    pad.hid.controller.digital_buttons[11].state = 0;
    pad.hid.controller.digital_buttons[10].state = 1; // guide
    pad.hid.controller.digital_buttons[0].state = 1; // up
    report = read_in(d, 1, h);
    check(report.size() == 20 && report[3] == 0x04 && report[2] == 0x01, "Guide byte 3 bit 2, up byte 2 bit 0");
    pad.hid.controller.analog_axes[1].value = 0; // left stick pushed up
    report = read_in(d, 1, h);
    check(report.size() == 20 && report[8] == 0xff && report[9] == 0x7f, "the left stick up: Y +32767");

    // The LED: 01 03 06 (quadrant 1 on), echoed back.
    const u8 led[3]{1, 3, 6};
    u32 count = 0;
    check(d.transaction(token::out, 1, std::span<u8>(const_cast<u8 *>(led), 3), count) == handshake::ack && d.led == 6,
          "an LED message sets the pattern");
    const auto echo = read_in(d, 1, h);
    check(h == handshake::ack && echo == std::vector<u8>{1, 3, 6}, "the pattern echoed back");

    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("xbox360 controller: all passed\n");
    return 0;
}
