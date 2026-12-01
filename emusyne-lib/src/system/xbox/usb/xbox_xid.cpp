#include "xbox_xid.h"
#include <algorithm>

namespace XBOX::USB {
namespace {
constexpr u8 device_descriptor[18]{
    18, 1, 0x10, 0x01, // USB 1.1
    0, 0, 0, 64, // class per interface, endpoint 0 of 64 bytes
    0x5e, 0x04, 0x02, 0x02, 0x00, 0x01, // Microsoft, Xbox gamepad 0202h, 1.00
    0, 0, 0, 1};
constexpr u8 configuration_descriptor[32]{
    9, 2, 32, 0, 1, 1, 0, 0x80, 50, // one interface, bus powered, 100 mA
    9, 4, 0, 0, 2, 0x58, 0x42, 0, 0, // XID class 58h, gamepad subclass 42h, two endpoints
    7, 5, 0x82, 3, 32, 0, 4, // input reports: interrupt IN, 32 bytes, every 4 ms
    7, 5, 0x02, 3, 32, 0, 4}; // output reports: interrupt OUT, 32 bytes, every 4 ms
// The XID descriptor: XID 1.00, a game controller (the Duke's subtype), 20-byte input and 6-byte
// output reports, no alternate product IDs.
constexpr u8 xid_descriptor[16]{0x10, 0x42, 0x00, 0x01, 0x01, 0x01, 20, 6, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
// A light gun: a Mad Catz Blaster's identity (its own hub, one expansion slot), the light-gun subtype 50h.
constexpr u8 gun_device_descriptor[18]{
    18, 1, 0x10, 0x01,
    0, 0, 0, 64,
    0x38, 0x07, 0x88, 0x45, 0x00, 0x01, // Mad Catz, Blaster 4588h, 1.00
    0, 0, 0, 1};
constexpr u8 gun_xid_descriptor[16]{0x10, 0x42, 0x00, 0x01, 0x01, 0x50, 20, 6, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
// GET_CAPABILITIES: which report bits the device drives (ones) rather than leaves at zero.
constexpr u8 input_capabilities[20]{0, 20, 0xff, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                     0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
constexpr u8 output_capabilities[6]{0, 6, 0xff, 0xff, 0xff, 0xff};
}

// Report: 0, its length, the digital buttons (up, down, left, right, start, back, left and right
// stick clicks from bit 0), a reserved byte, the analog buttons A, B, X, Y, black and white and
// the left and right triggers as 0-255, then the sticks' X and Y as signed 16-bit values, X
// growing rightward and Y upward.
std::array<u8, gamepad::report_size> gamepad::controls() const {
    if (kind == variant::light_gun) return gun_controls();
    std::array<u8, report_size> r{};
    r[1] = report_size;
    const auto held = [&](size_t n) { return n < buttons.size() && buttons[n] && buttons[n]->state; };
    const auto axis = [&](size_t n, u32 neutral) { return n < axes.size() && axes[n] ? axes[n]->value : neutral; };
    for (u32 bit = 0; bit < 8; ++bit) if (held(bit)) r[2] |= static_cast<u8>(1u << bit);
    for (u32 n = 0; n < 6; ++n) r[4 + n] = held(8 + n) ? 0xff : 0;
    r[10] = static_cast<u8>(std::min<u32>(axis(4, 0), 65535) >> 8);
    r[11] = static_cast<u8>(std::min<u32>(axis(5, 0), 65535) >> 8);
    const auto put = [&](u32 at, i32 value) {
        value = std::clamp(value, -32768, 32767);
        r[at] = static_cast<u8>(value);
        r[at + 1] = static_cast<u8>(static_cast<u32>(value) >> 8);
    };
    put(12, static_cast<i32>(axis(0, 32768)) - 32768);
    put(14, 32768 - static_cast<i32>(axis(1, 32768)));
    put(16, static_cast<i32>(axis(2, 32768)) - 32768);
    put(18, 32768 - static_cast<i32>(axis(3, 32768)));
    return r;
}

// A light gun's report: the d-pad and START as the gamepad's, ONSCREEN (2000h) while it points at the
// picture, the trigger as A and B as B (0 or 255), and the aim in the left stick's fields: the picture's
// centre 0, its left and bottom edges -32768, its right and top edges 32767, as XInputGetState gives it
// in every video mode. Off the picture the aim is 0, 0 with ONSCREEN clear. The frame and line doubler
// bits (4000h, 8000h) stay clear.
std::array<u8, gamepad::report_size> gamepad::gun_controls() const {
    std::array<u8, report_size> r{};
    r[1] = report_size;
    if (!gun) return r;
    const auto &aim = gun->aim;
    const auto &picture = gun->params;
    r[2] = static_cast<u8>((aim.up ? 1 : 0) | (aim.down ? 2 : 0) | (aim.left ? 4 : 0) | (aim.right ? 8 : 0) |
                           (aim.start ? 0x10 : 0));
    r[4] = aim.trigger ? 0xff : 0;
    r[5] = aim.b ? 0xff : 0;
    if (aim.onscreen && picture.width > 0 && picture.height > 0) {
        r[3] = 0x20;
        const auto across = [](i32 at, i32 size) {
            const i64 scaled = ((2 * static_cast<i64>(at) + 1) * 65536) / (2 * static_cast<i64>(size)) - 32768;
            return static_cast<i32>(std::clamp<i64>(scaled, -32768, 32767));
        };
        const i32 x = across(aim.x, picture.width), y = -1 - across(aim.y, picture.height);
        r[12] = static_cast<u8>(x); r[13] = static_cast<u8>(static_cast<u32>(x) >> 8);
        r[14] = static_cast<u8>(y); r[15] = static_cast<u8>(static_cast<u32>(y) >> 8);
    }
    return r;
}

void gamepad::bus_reset() {
    device::bus_reset();
    reported = false;
    play_rumble({});
}

bool gamepad::configure(u8 value) {
    reported = false;
    return value <= 1;
}

std::span<const u8> gamepad::descriptor(u8 type, u8) const {
    if (type == 1)
        return kind == variant::light_gun ? std::span<const u8>(gun_device_descriptor) : std::span<const u8>(device_descriptor);
    if (type == 2) return configuration_descriptor;
    return {};
}

// Output report: 0, its length (a Controller S ignores one that is not 6), then the left and
// right motors' strengths.
void gamepad::set_rumble(std::span<const u8> data) {
    if (data.size() < 6 || data[1] != 6) return;
    play_rumble({static_cast<u16>(data[2] | data[3] << 8), static_cast<u16>(data[4] | data[5] << 8)});
}

// The motors run at their strengths until the next report.
void gamepad::play_rumble(std::array<u16, 2> strengths) {
    if (strengths == rumble) return;
    rumble = strengths;
    if (!host) return;
    host->rumble.low = rumble[0] / 65535.0f;
    host->rumble.high = rumble[1] / 65535.0f;
    host->rumble.duration_ms = 0;
    host->rumble.seq++;
}

bool gamepad::request(const setup_packet &s, std::span<const u8> data, std::vector<u8> &reply) {
    const auto give = [&](std::span<const u8> bytes) {
        reply.assign(bytes.begin(), bytes.end());
        return true;
    };
    // XID vendor requests to the interface: the XID descriptor and the report capabilities.
    if (s.request_type == 0xc1 && s.request == 0x06 && s.value == 0x4200)
        return give(kind == variant::light_gun ? std::span<const u8>(gun_xid_descriptor) : std::span<const u8>(xid_descriptor));
    if (s.request_type == 0xc1 && s.request == 0x01 && s.value == 0x0100) return give(input_capabilities);
    if (s.request_type == 0xc1 && s.request == 0x01 && s.value == 0x0200) return give(output_capabilities);
    // HID-style GET_REPORT (the input report) and SET_REPORT (the output report).
    if (s.request_type == 0xa1 && s.request == 0x01 && s.value == 0x0100) {
        const auto now = report();
        return give(now);
    }
    if (s.request_type == 0x21 && s.request == 0x09 && s.value == 0x0200) {
        set_rumble(data);
        return true;
    }
    // A light gun's calibration, output report 01h: 01h, its length (0Ah), then the centre target's X and
    // Y and the upper-left target's, little-endian. A gun that refuses it leaves a game at its
    // calibration screen.
    if (kind == variant::light_gun && s.request_type == 0x21 && s.request == 0x09 && s.value == 0x0201) {
        if (data.size() >= 10 && data[0] == 0x01)
            for (u32 n = 0; n < 4; ++n) calibration[n] = static_cast<i16>(data[2 + 2 * n] | data[3 + 2 * n] << 8);
        return true;
    }
    return false;
}

// The input endpoint reports when the controls change, and after configuration; between changes
// it has nothing new and NAKs the poll.
handshake gamepad::data_in(u8 endpoint, std::span<u8> data, u32 &count) {
    if (endpoint != 2) return handshake::stall;
    const auto now = report();
    if (reported && now == last) return handshake::nak;
    last = now;
    reported = true;
    count = static_cast<u32>(std::min<size_t>(data.size(), report_size));
    std::copy_n(now.begin(), count, data.begin());
    return handshake::ack;
}

handshake gamepad::data_out(u8 endpoint, std::span<const u8> data) {
    if (endpoint != 2) return handshake::stall;
    set_rumble(data);
    return handshake::ack;
}
}
