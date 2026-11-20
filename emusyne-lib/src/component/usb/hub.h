#pragma once
#include "device.h"
#include <array>

namespace USB {
// A compound device's hub has functions wired to fixed ports, which it reports as not removable.
struct hub : device {
    struct port {
        device *attached{};
        u16 status{}, change{};
        u8 reset_frames{};
    };
    static constexpr u8 max_ports = 7;
    hub(u16 vendor, u16 product, u8 port_count, u8 fixed, bool compound);
    const u8 port_count;
    std::array<port, max_ports> ports{};

    void attach(u8 number, device *plugged);
    void bus_reset() override;
    void start_of_frame() override;
    device *route(u8 target) override;
protected:
    u8 control_packet_size() const override { return device_descriptor[7]; }
    std::span<const u8> descriptor(u8 type, u8 index) const override;
    bool request(const setup_packet &setup, std::span<const u8> data, std::vector<u8> &reply) override;
    handshake data_in(u8 endpoint, std::span<u8> data, u32 &count) override;
private:
    bool set_port_feature(port &p, u16 feature);
    bool clear_port_feature(port &p, u16 feature);
    std::array<u8, 18> device_descriptor{};
    std::array<u8, 25> configuration_descriptor{};
    std::array<u8, 9> hub_descriptor{};
};
}
