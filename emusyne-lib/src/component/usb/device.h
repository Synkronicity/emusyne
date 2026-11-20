#pragma once
#include "helpers/int.h"
#include <span>
#include <vector>

namespace USB {
enum class handshake : u8 { ack, nak, stall };
enum class token : u8 { setup, out, in };
struct setup_packet {
    u8 request_type{}, request{};
    u16 value{}, index{}, length{};
    static setup_packet parse(std::span<const u8, 8> bytes);
    bool device_to_host() const { return request_type & 0x80; }
    u8 kind() const { return (request_type >> 5) & 3; } // 0 standard, 1 class, 2 vendor
    u8 recipient() const { return request_type & 31; } // 0 device, 1 interface, 2 endpoint, 3 other
};
// A full-speed USB 1.1 function: its address and configuration, a default control pipe that
// runs each control transfer's setup, data and status stages, and the data endpoints a device adds.
struct device {
    virtual ~device() = default;
    u8 address{}; // SET_ADDRESS's; 0 in the default state
    u8 configuration{}; // SET_CONFIGURATION's; 0 when unconfigured

    // A reset from the port upstream: back to the default state.
    virtual void bus_reset();
    // Each millisecond frame start while the port upstream is enabled.
    virtual void start_of_frame() {}
    // A hub forwards to the devices behind the ports it has enabled.
    virtual device *route(u8 target) { return address == target ? this : nullptr; }
    // SETUP and OUT carry data.
    handshake transaction(token pid, u8 endpoint, std::span<u8> data, u32 &count);
protected:
    // The descriptors GET_DESCRIPTOR returns: device, configuration with its interfaces and
    // endpoints, strings.
    virtual u8 control_packet_size() const = 0;
    virtual std::span<const u8> descriptor(u8 type, u8 index) const = 0;
    // A class or vendor request. An IN request returns at most wLength; an OUT request
    // receives its data stage.
    virtual bool request(const setup_packet &setup, std::span<const u8> data, std::vector<u8> &reply) = 0;
    // A configured device's data endpoints (1-15).
    virtual handshake data_in(u8 endpoint, std::span<u8> data, u32 &count) { return handshake::stall; }
    virtual handshake data_out(u8 endpoint, std::span<const u8> data) { return handshake::stall; }
    // A new configuration; 0 unconfigures.
    virtual bool configure(u8 value);
private:
    enum class stage : u8 { idle, data_in, data_out, status_in, stalled };
    bool standard_request(const setup_packet &setup, std::vector<u8> &reply);
    bool run(const setup_packet &setup, std::span<const u8> data);
    stage control{stage::idle};
    setup_packet pending{};
    std::vector<u8> reply, received;
    u32 sent{};
    u8 new_address{};
    bool address_pending{};
};
}
