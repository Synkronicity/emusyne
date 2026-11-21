#pragma once
#include "component/usb/device.h"
#include "helpers/physical_io.h"
#include <array>

namespace XBOX::USB {
using ::USB::device;
using ::USB::handshake;
using ::USB::setup_packet;
// The Xbox gamepad's XID function, the original "Duke" controller: a 20-byte input report on
// interrupt endpoint 2 IN and the rumble motors' 6-byte output report on endpoint 2 OUT.
struct gamepad final : device {
    static constexpr u32 report_size = 20;
    std::vector<HID_digital_button *> buttons;
    std::vector<HID_analog_axis *> axes;
    // The left motor is the heavy, low-frequency one.
    std::array<u16, 2> rumble{};
    JSM_CONTROLLER *host{};

    std::array<u8, report_size> report() const { return latched_valid ? latched : controls(); }
    std::array<u8, report_size> controls() const;
    void latch() {
        latched = controls();
        latched_valid = true;
    }

    void unlatch() { latched_valid = false; }
    void bus_reset() override;
protected:
    u8 control_packet_size() const override { return 64; }
    std::span<const u8> descriptor(u8 type, u8 index) const override;
    bool request(const setup_packet &setup, std::span<const u8> data, std::vector<u8> &reply) override;
    handshake data_in(u8 endpoint, std::span<u8> data, u32 &count) override;
    handshake data_out(u8 endpoint, std::span<const u8> data) override;
    bool configure(u8 value) override;
private:
    void set_rumble(std::span<const u8> data);
    void play_rumble(std::array<u16, 2> strengths);
    std::array<u8, report_size> last{};
    bool reported{};
    std::array<u8, report_size> latched{};
    bool latched_valid{};
};
}
