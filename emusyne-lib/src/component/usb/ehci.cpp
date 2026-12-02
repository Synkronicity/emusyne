#include "ehci.h"

#include "helpers/report_unmodelled.h"

namespace USB::EHCI {

namespace {
// PORTSC (EHCI 2.3.9).
constexpr u32 CONNECTED = 1, CONNECT_CHANGE = 2, ENABLED = 4, ENABLE_CHANGE = 8, OVERCURRENT_CHANGE = 0x20,
              FORCE_RESUME = 0x40, SUSPEND = 0x80, PORT_RESET = 0x100, POWER = 0x1000, OWNER = 0x2000,
              INDICATOR = 0xc000, TEST = 0xf0000, WAKE = 0x700000;
constexpr u32 CHANGES = CONNECT_CHANGE | ENABLE_CHANGE | OVERCURRENT_CHANGE;
} // namespace

void core::reset() {
    command = 0x00080000; // interrupt threshold 8 microframes (EHCI 2.3.1's default)
    status = HALTED;
    interrupt_enable = frame_index = segment = periodic_base = async_address = config_flag = 0;
    // No device attached; the companion controllers own the ports until CONFIGFLAG is set. PP's
    // reset value follows HCSPARAMS' PPC, which no source gives: 0 here, as a controller with port
    // power switches has it.
    for (u32 &p : ports) p = OWNER;
    started = 0;
    index_at_start = 0;
}

u32 core::index_now(u64 now) const {
    if (!running()) return frame_index;
    return (index_at_start + static_cast<u32>((now - started) / microframe)) & 0x3fff;
}

void core::advance(u64 now) {
    if (!running()) return;
    // The frame list rollover: the index's bit for the list size toggling (1024 entries: bit 13).
    const u32 size_bit = 13 - ((command >> 2) & 3);
    const u64 elapsed = (now - started) / microframe;
    const u64 before = index_at_start, after = before + elapsed;
    if ((after >> size_bit) != (before >> size_bit)) status |= FRAME_ROLLOVER;
    // Keep the counter's base close to now, so `elapsed` stays small.
    index_at_start = static_cast<u32>(after & 0x3fff);
    started += elapsed * microframe;
}

bool core::read(u32 offset, u32 width, u32 &value, u64 now, const char *&why) {
    value = 0;
    if (offset < cap_length) {
        // The capability registers: CAPLENGTH (byte 0), HCIVERSION (bytes 2-3), HCSPARAMS (4).
        if (offset == 0 && (width == 1 || width == 4)) {
            value = cap_length;
            if (width == 4) {
                value |= 0x0100u << 16;
                report_unmodelled("USB EHCI", "HCIVERSION read: 1.00, the only version EHCI has, not checked on the board");
            }
            return true;
        }
        if (offset == 2 && width == 2) {
            value = 0x0100;
            report_unmodelled("USB EHCI", "HCIVERSION read: 1.00, the only version EHCI has, not checked on the board");
            return true;
        }
        why = "a capability register no source gives (HCSPARAMS beyond the port count, HCCPARAMS, HCSP-PORTROUTE)";
        return false;
    }
    if (width != 4 || (offset & 3)) {
        why = "an operational register read narrower than 32 bits";
        return false;
    }
    advance(now);
    const u32 o = offset - cap_length;
    switch (o) {
        case 0x00: value = command; return true;
        case 0x04: value = status; return true;
        case 0x08: value = interrupt_enable; return true;
        case 0x0c: value = index_now(now); return true;
        case 0x10: value = segment; return true;
        case 0x14: value = periodic_base; return true;
        case 0x18: value = async_address; return true;
        case 0x40: value = config_flag; return true;
    }
    if (o >= 0x44 && o < 0x44 + 4u * port_count) {
        value = ports[(o - 0x44) / 4];
        return true;
    }
    why = "an operational register not modelled";
    return false;
}

void core::port_write(u32 &port, u32 value) {
    u32 p = port & ~CHANGES;
    p |= port & CHANGES & ~value; // the change bits clear where written 1
    if (!(value & ENABLED)) p &= ~ENABLED; // software only disables
    // Writable: force resume, suspend, reset, power, owner, the indicators, test mode, the wake
    // enables. With no device, a reset ends with the port still disabled.
    constexpr u32 WRITABLE = FORCE_RESUME | SUSPEND | PORT_RESET | POWER | OWNER | INDICATOR | TEST | WAKE;
    p = (p & ~WRITABLE) | (value & WRITABLE);
    if ((value & TEST) && !(port & TEST))
        report_unmodelled("USB EHCI", "a port test mode set: no test signalling is modelled", value);
    port = p & ~CONNECTED;
}

bool core::write(u32 offset, u32 width, u32 value, u64 now, const char *&why) {
    if (offset < cap_length) {
        why = "a write to a capability register (read-only)";
        return false;
    }
    if (width != 4 || (offset & 3)) {
        why = "an operational register written narrower than 32 bits";
        return false;
    }
    advance(now);
    const u32 o = offset - cap_length;
    switch (o) {
        case 0x00: {
            if (value & HCRESET) {
                reset();
                return true;
            }
            if (value & 0xc)
                report_unmodelled("USB EHCI", "a frame list size other than 1024 asked for: HCCPARAMS (no source) decides whether it can be", value);
            const bool was = running();
            if (!was && (value & RUN)) {
                started = now;
                index_at_start = frame_index;
            } else if (was && !(value & RUN)) {
                frame_index = index_now(now);
            }
            command = value & ~(HCRESET | ASYNC_DOORBELL);
            status = (status & ~(HALTED | PERIODIC_STATUS | ASYNC_STATUS)) | (running() ? 0 : HALTED) |
                     ((value & PERIODIC_ENABLE) ? PERIODIC_STATUS : 0) | ((value & ASYNC_ENABLE) ? ASYNC_STATUS : 0);
            // The async advance doorbell: nothing caches the async schedule, so it advances at once.
            if (value & ASYNC_DOORBELL) status |= ASYNC_ADVANCE;
            if (running() && (value & (PERIODIC_ENABLE | ASYNC_ENABLE)) && !schedules_reported) {
                schedules_reported = true;
                report_unmodelled("USB EHCI", "a schedule enabled: the schedules are not walked (no device is attached to reach)", value);
            }
            return true;
        }
        case 0x04: status &= ~(value & 0x3f); return true;
        case 0x08: interrupt_enable = value & 0x3f; return true;
        case 0x0c:
            if (running()) {
                why = "FRINDEX written while the controller runs (EHCI: only while halted)";
                return false;
            }
            frame_index = value & 0x3fff;
            return true;
        case 0x10: segment = value; return true;
        case 0x14: periodic_base = value & ~0xfffu; return true;
        case 0x18: async_address = value & ~0x1fu; return true;
        case 0x40: {
            // CONFIGFLAG set: every port is routed to this controller (EHCI 4.2.1).
            if ((value & 1) && !(config_flag & 1))
                for (u32 i = 0; i < port_count; ++i) ports[i] &= ~OWNER;
            if (!(value & 1) && (config_flag & 1))
                for (u32 i = 0; i < port_count; ++i) ports[i] |= OWNER;
            config_flag = value & 1;
            return true;
        }
    }
    if (o >= 0x44 && o < 0x44 + 4u * port_count) {
        port_write(ports[(o - 0x44) / 4], value);
        return true;
    }
    why = "an operational register not modelled";
    return false;
}

} // namespace USB::EHCI
