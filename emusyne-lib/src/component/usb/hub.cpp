#include "hub.h"

namespace USB {
namespace {
// wPortStatus and wPortChange bits.
constexpr u16 port_connection = 0x0001, port_enable = 0x0002, port_suspend = 0x0004, port_reset = 0x0010, port_power = 0x0100;
constexpr u16 change_connection = 0x0001, change_enable = 0x0002, change_suspend = 0x0004, change_reset = 0x0010;
constexpr u16 feature_enable = 1, feature_suspend = 2, feature_reset = 4, feature_power = 8;
constexpr u16 feature_change_connection = 16, feature_change_enable = 17, feature_change_suspend = 18,
    feature_change_over_current = 19, feature_change_reset = 20;
// A port reset lasts 10 ms.
constexpr u8 reset_duration = 10;
}

hub::hub(u16 vendor, u16 product, u8 count, u8 fixed, bool compound) : port_count(count) {
    device_descriptor = {18, 1, 0x10, 0x01, // USB 1.1
        9, 0, 0, 8, // hub class, endpoint 0 of 8 bytes
        static_cast<u8>(vendor), static_cast<u8>(vendor >> 8), static_cast<u8>(product), static_cast<u8>(product >> 8), 0x00, 0x01, 0, 0, 0, 1};
    configuration_descriptor = {9, 2, 25, 0, 1, 1, 0, 0x80, 50, // one interface, bus powered, 100 mA
        9, 4, 0, 0, 1, 9, 0, 0, 0, // hub class, one endpoint
        7, 5, 0x81, 3, 1, 0, 0xff}; // status change: interrupt IN, 1 byte, every 255 ms
    hub_descriptor = {9, 0x29, count,
        static_cast<u8>(compound ? 0x05 : 0x01), 0x00, // per-port power switching
        50, 100, // power good 100 ms after power on; 100 mA for the hub itself
        fixed, 0xff};
}

void hub::attach(u8 number, device *plugged) {
    auto &p = ports[number - 1];
    p.attached = plugged;
    if (!(p.status & port_power)) return;
    if (plugged) p.status |= port_connection;
    else p.status &= ~(port_connection | port_enable | port_suspend | port_reset);
    p.change |= change_connection;
    if (plugged) plugged->bus_reset();
}

void hub::bus_reset() {
    device::bus_reset();
    // A reset hub's ports lose power; the devices behind them start over when power returns.
    for (u8 n = 0; n < port_count; ++n) {
        auto &p = ports[n];
        p.status = p.change = 0; p.reset_frames = 0;
        if (p.attached) p.attached->bus_reset();
    }
}

void hub::start_of_frame() {
    for (u8 n = 0; n < port_count; ++n) {
        auto &p = ports[n];
        if (p.reset_frames && !--p.reset_frames) {
            p.status = (p.status & ~port_reset) | port_enable;
            p.change |= change_reset;
            if (p.attached) p.attached->bus_reset();
        }
        if (p.attached && (p.status & port_enable) && !(p.status & port_suspend)) p.attached->start_of_frame();
    }
}

device *hub::route(u8 target) {
    if (address == target) return this;
    for (u8 n = 0; n < port_count; ++n)
        if (const auto &p = ports[n]; p.attached && (p.status & port_enable) && !(p.status & port_suspend))
            if (device *found = p.attached->route(target)) return found;
    return nullptr;
}

std::span<const u8> hub::descriptor(u8 type, u8) const {
    if (type == 1) return device_descriptor;
    if (type == 2) return configuration_descriptor;
    return {};
}

bool hub::set_port_feature(port &p, u16 feature) {
    switch (feature) {
        case feature_power:
            if (!(p.status & port_power)) {
                p.status |= port_power;
                if (p.attached) { p.status |= port_connection; p.change |= change_connection; }
            }
            return true;
        case feature_reset:
            if (p.status & port_connection) { p.status |= port_reset; p.reset_frames = reset_duration; }
            return true;
        case feature_enable:
            if (p.status & port_connection) p.status |= port_enable;
            return true;
        case feature_suspend:
            if (p.status & port_enable) p.status |= port_suspend;
            return true;
        default: return false;
    }
}

bool hub::clear_port_feature(port &p, u16 feature) {
    switch (feature) {
        case feature_power:
            p.status = 0; p.reset_frames = 0;
            if (p.attached) p.attached->bus_reset();
            return true;
        case feature_enable: p.status &= ~(port_enable | port_suspend); return true;
        case feature_suspend:
            if (p.status & port_suspend) { p.status &= ~port_suspend; p.change |= change_suspend; }
            return true;
        case feature_change_connection: p.change &= ~change_connection; return true;
        case feature_change_enable: p.change &= ~change_enable; return true;
        case feature_change_suspend: p.change &= ~change_suspend; return true;
        case feature_change_over_current: return true;
        case feature_change_reset: p.change &= ~change_reset; return true;
        default: return false;
    }
}

bool hub::request(const setup_packet &s, std::span<const u8>, std::vector<u8> &reply) {
    if (s.kind() != 1) return false;
    const bool to_port = s.recipient() == 3;
    if (to_port && (s.index < 1 || s.index > port_count)) return false;
    auto &p = ports[to_port ? s.index - 1 : 0];
    switch (s.request) {
        case 0x00: // GET_STATUS: the hub's (local power good, no over-current) or a port's
            if (!s.device_to_host()) return false;
            if (!to_port) { reply = {0, 0, 0, 0}; return true; }
            reply = {static_cast<u8>(p.status), static_cast<u8>(p.status >> 8), static_cast<u8>(p.change), static_cast<u8>(p.change >> 8)};
            return true;
        case 0x01: // CLEAR_FEATURE
            if (s.device_to_host()) return false;
            return to_port ? clear_port_feature(p, s.value) : s.value <= 1; // C_HUB_LOCAL_POWER, C_HUB_OVER_CURRENT
        case 0x03: // SET_FEATURE
            if (s.device_to_host()) return false;
            return to_port && set_port_feature(p, s.value);
        case 0x06: // GET_DESCRIPTOR: the hub descriptor
            if (!s.device_to_host() || to_port || (s.value >> 8) != 0x29) return false;
            reply.assign(hub_descriptor.begin(), hub_descriptor.end());
            return true;
        default: return false;
    }
}

// The status change endpoint names each port with a change pending (bit n for port n); with
// none, it has nothing to say and NAKs the poll.
handshake hub::data_in(u8 endpoint, std::span<u8> data, u32 &count) {
    if (endpoint != 1) return handshake::stall;
    u8 bitmap = 0;
    for (u8 n = 0; n < port_count; ++n) if (ports[n].change) bitmap |= static_cast<u8>(2u << n);
    if (!bitmap) return handshake::nak;
    if (data.empty()) return handshake::ack;
    data[0] = bitmap; count = 1;
    return handshake::ack;
}
}
