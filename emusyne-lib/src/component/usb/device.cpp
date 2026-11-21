#include "device.h"
#include <algorithm>

namespace USB {
setup_packet setup_packet::parse(std::span<const u8, 8> b) {
    return {b[0], b[1], static_cast<u16>(b[2] | b[3] << 8), static_cast<u16>(b[4] | b[5] << 8), static_cast<u16>(b[6] | b[7] << 8)};
}

void device::bus_reset() {
    address = configuration = 0;
    control = stage::idle;
    reply.clear(); received.clear();
    sent = 0; address_pending = false;
    configure(0);
}

bool device::configure(u8 value) { return value <= 1; }

bool device::standard_request(const setup_packet &s, std::vector<u8> &out) {
    switch (s.request) {
        case 0x00: // GET_STATUS: bus powered, no remote wakeup, endpoints not halted
            if (!s.device_to_host()) return false;
            out = {0, 0}; return true;
        case 0x01: case 0x03: // CLEAR_FEATURE, SET_FEATURE: endpoint halt and remote wakeup
            return !s.device_to_host();
        case 0x05: // SET_ADDRESS, effective once the status stage completes
            if (s.device_to_host() || s.value > 127) return false;
            new_address = static_cast<u8>(s.value); address_pending = true; return true;
        case 0x06: { // GET_DESCRIPTOR
            if (!s.device_to_host()) return false;
            const auto bytes = descriptor(static_cast<u8>(s.value >> 8), static_cast<u8>(s.value));
            if (bytes.empty()) return false;
            out.assign(bytes.begin(), bytes.end()); return true;
        }
        case 0x08: // GET_CONFIGURATION
            if (!s.device_to_host()) return false;
            out = {configuration}; return true;
        case 0x09: // SET_CONFIGURATION
            if (s.device_to_host() || !configure(static_cast<u8>(s.value))) return false;
            configuration = static_cast<u8>(s.value); return true;
        case 0x0a: // GET_INTERFACE
            if (!s.device_to_host() || !configuration) return false;
            out = {0}; return true;
        case 0x0b: // SET_INTERFACE
            return !s.device_to_host() && configuration && !s.value;
        default: return false;
    }
}

bool device::run(const setup_packet &s, std::span<const u8> data) {
    reply.clear();
    if (s.kind() == 0 && !standard_request(s, reply)) return false;
    if (s.kind() != 0 && !request(s, data, reply)) return false;
    if (reply.size() > s.length) reply.resize(s.length);
    return true;
}

handshake device::transaction(token pid, u8 endpoint, std::span<u8> data, u32 &count) {
    count = 0;
    if (endpoint) {
        if (!configuration) return handshake::stall;
        if (pid == token::in) return data_in(endpoint, data, count);
        if (pid == token::out) return data_out(endpoint, data);
        return handshake::stall;
    }
    switch (pid) {
        case token::setup: {
            // A SETUP always starts a new transfer, abandoning any the host left unfinished.
            if (data.size() != 8) return handshake::stall;
            pending = setup_packet::parse(std::span<const u8, 8>(data.data(), 8));
            sent = 0; received.clear(); address_pending = false;
            if (pending.device_to_host())
                control = run(pending, {}) ? stage::data_in : stage::stalled;
            else if (pending.length) control = stage::data_out;
            else control = run(pending, {}) ? stage::status_in : stage::stalled;
            return handshake::ack;
        }
        case token::in:
            if (control == stage::data_in) {
                count = static_cast<u32>(std::min<size_t>({data.size(), static_cast<size_t>(control_packet_size()), reply.size() - sent}));
                std::copy_n(reply.begin() + sent, count, data.begin());
                sent += count;
                return handshake::ack;
            }
            if (control == stage::status_in) {
                if (address_pending) { address = new_address; address_pending = false; }
                control = stage::idle;
                return handshake::ack;
            }
            return handshake::stall;
        case token::out:
            if (control == stage::data_out) {
                received.insert(received.end(), data.begin(), data.end());
                if (received.size() >= pending.length) {
                    received.resize(pending.length);
                    control = run(pending, received) ? stage::status_in : stage::stalled;
                }
                return handshake::ack;
            }
            // The status stage after an IN data stage.
            if (control == stage::data_in) {
                control = stage::idle;
                return handshake::ack;
            }
            return handshake::stall;
    }
    return handshake::stall;
}
}
