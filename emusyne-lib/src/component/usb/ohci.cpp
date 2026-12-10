#include "ohci.h"
#include "helpers/report_unmodelled.h"
#include "device.h"
#include <algorithm>
#include <cstdio>

namespace USB::OHCI {
namespace {
// HcControl and HcCommandStatus.
constexpr u32 periodic_list_enable = 1u << 2, isochronous_enable = 1u << 3, control_list_enable = 1u << 4,
    bulk_list_enable = 1u << 5;
constexpr u32 host_controller_reset = 1, control_list_filled = 2, bulk_list_filled = 4;
// HcRhPortStatus.
constexpr u32 current_connect = 1, port_enable = 2, port_suspend = 4, port_reset = 0x10, port_power = 0x100,
    enable_change = 0x20000, suspend_change = 0x40000, reset_change = 0x100000, connect_change = 0x10000,
    change_bits = 0x1f0000;
// A port reset lasts 10 ms.
constexpr u8 reset_duration = 10;
// TD condition codes.
constexpr u32 no_error = 0, stall = 4, device_not_responding = 5, data_overrun = 8, data_underrun = 9;
constexpr u32 frame_budget = 64;
}

void core::reset() {
    const auto kept = ports;
    const u8 count = port_count;
    const u64 ticks = frame_ticks;
    const char *unsourced = unsourced_descriptors;
    *this = {};
    port_count = count; frame_ticks = ticks; unsourced_descriptors = unsourced;
    frame_interval = 0x27782edfu;
    low_speed_threshold = 0x628;
    root_descriptor_a = 0x200 | port_count; // no power switching: the ports are always powered
    for (u8 n = 0; n < port_count; ++n) {
        if (!kept[n].device) continue;
        ports[n].device = kept[n].device;
        ports[n].status = current_connect | connect_change;
        ports[n].device->bus_reset();
        interrupt_status |= root_hub_status_change;
    }
}

bool core::read(u32 offset, u8 width, u32 &value, u64 now) const {
    if (width != 4 || (offset & 3)) return false;
    if (offset >= 0x54 && offset < 0x54 + 4u * port_count) {
        const u32 n = (offset - 0x54) / 4;
        value = ports[n].status | port_power;
        return true;
    }
    switch (offset) {
        case 0x00: value = 0x10; return true; // OHCI 1.0
        case 0x04: value = control; return true;
        case 0x08: value = command; return true;
        case 0x0c: value = interrupt_status; return true;
        case 0x10: case 0x14: value = interrupt_enable; return true;
        case 0x18: value = hcca; return true;
        case 0x1c: value = 0; return true;
        case 0x20: value = control_head; return true;
        case 0x24: value = control_current; return true;
        case 0x28: value = bulk_head; return true;
        case 0x2c: value = bulk_current; return true;
        case 0x30: value = done_head; return true;
        case 0x34: value = frame_interval; return true;
        case 0x38: { // HcFmRemaining: the frame's bit times left, with the interval toggle
            const u32 interval = frame_interval & 0x3fff;
            u32 remaining = 0;
            if (next_frame && frame_ticks && now < next_frame)
                remaining = static_cast<u32>(std::min<u64>(interval, (next_frame - now) * interval / frame_ticks));
            value = (frame_interval & 0x80000000u) | remaining; return true;
        }
        case 0x3c: value = frame_number; return true;
        case 0x40: value = periodic_start; return true;
        case 0x44: value = low_speed_threshold; return true;
        case 0x48:
        case 0x4c:
            if (unsourced_descriptors)
                report_unmodelled("USB OHCI", unsourced_descriptors, offset);
            value = offset == 0x48 ? root_descriptor_a : root_descriptor_b;
            return true;
        case 0x50: value = root_status; return true;
        default:
            if (offset >= 0x54 && offset < 0x1000) { // reserved: no register of the OHCI set
                report_unmodelled("USB OHCI", "reserved register read (0 assumed)", offset);
                value = 0; return true;
            }
            return false;
    }
}

bool core::write(u32 offset, u8 width, u32 value) {
    if (width != 4 || (offset & 3)) return false;
    if (offset >= 0x54 && offset < 0x54 + 4u * port_count) {
        port_write(ports[(offset - 0x54) / 4], value);
        return true;
    }
    switch (offset) {
        case 0x00: return true;
        case 0x04: control = value & 0x7ff; return true;
        case 0x08:
            // A software reset leaves the controller suspended (USBSUSPEND).
            if (value & host_controller_reset) { reset(); control = 0xc0; return true; }
            command |= value & (control_list_filled | bulk_list_filled);
            return true;
        case 0x0c: interrupt_status &= ~value; return true;
        case 0x10: interrupt_enable |= value; return true;
        case 0x14: interrupt_enable &= ~value; return true;
        case 0x18: hcca = value & 0xffffff00u; return true;
        case 0x1c: return true;
        case 0x20: control_head = value & 0xfffffff0u; return true;
        case 0x24: control_current = value & 0xfffffff0u; return true;
        case 0x28: bulk_head = value & 0xfffffff0u; return true;
        case 0x2c: bulk_current = value & 0xfffffff0u; return true;
        case 0x30: return true;
        case 0x34: frame_interval = value & 0xffff3fffu; return true;
        case 0x38: case 0x3c: return true;
        case 0x40: periodic_start = value & 0x3fff; return true;
        case 0x44: low_speed_threshold = value & 0xfff; return true;
        case 0x48: return true;
        case 0x4c: root_descriptor_b = value; return true;
        case 0x50:
            if (value & 0x80000000u) root_status &= ~0x8000u;
            if (value & 0x00008000u) root_status |= 0x8000u;
            root_status &= ~(value & 0x00030000u);
            return true;
        default:
            // nxdk's host driver, taken from a Nuvoton library, clears a bit of that chip's
            // HcMiscControl here (+20Ch with four ports) as it starts.
            if (offset >= 0x54 && offset < 0x1000) {
                report_unmodelled("USB OHCI", "reserved register write (ignored)", offset);
                return true;
            }
            return false;
    }
}

// Writes to a port: ones clear change bits and request enable, suspend, resume or reset. Asked to
// enable, suspend or reset a port with nothing connected, the root hub reports the missing
// connection instead.
void core::port_write(port &p, u32 value) {
    const u32 before = p.status & change_bits;
    p.status &= ~(value & change_bits);
    if (!(p.status & current_connect)) {
        if (value & (2 | 4 | 0x10)) p.status |= connect_change;
    } else {
        if (value & 1) p.status &= ~(port_enable | port_suspend);
        if (value & 2) p.status |= port_enable;
        if ((value & 4) && (p.status & port_enable)) p.status |= port_suspend;
        if ((value & 8) && (p.status & port_suspend)) p.status = (p.status & ~port_suspend) | suspend_change;
        if (value & 0x10) { p.status |= port_reset; p.reset_frames = reset_duration; }
    }
    if ((p.status & change_bits) & ~before) interrupt_status |= root_hub_status_change;
}

void core::attach(u8 index, device *device) {
    auto &p = ports[index];
    const bool was_enabled = p.status & port_enable;
    p.device = device; p.reset_frames = 0;
    p.status &= ~(current_connect | port_enable | port_suspend | port_reset);
    if (device) { p.status |= current_connect; device->bus_reset(); }
    else if (was_enabled) p.status |= enable_change;
    p.status |= connect_change;
    interrupt_status |= root_hub_status_change;
}

device *core::find(u8 address) const {
    for (u8 n = 0; n < port_count; ++n) {
        const auto &p = ports[n];
        if (p.device && (p.status & port_enable) && !(p.status & (port_suspend | port_reset)))
            if (device *found = p.device->route(address)) return found;
    }
    return nullptr;
}

// A bus-master access host memory refuses: the controller reports an unrecoverable error and
// stops (USBSUSPEND) until software resets it.
void core::fault() {
    std::fprintf(stderr, "[usb-ohci] unrecoverable error: host memory refused a list or buffer access; the controller "
                         "stops until its driver resets it (and finds every device again)\n");
    interrupt_status |= unrecoverable_error;
    control = (control & ~0xc0u) | 0xc0u;
}

// A data endpoint's STALL or a device that does not answer: a driver retries a few times, then resets the device or
// the hub it is behind, and a game sees the device removed. The first few since the controller's reset are said.
void core::say_failure(u8 function, u8 endpoint, u32 code, bool isochronous) {
    if (failures_said >= 16) return;
    ++failures_said;
    std::fprintf(stderr, "[usb-ohci] device %u endpoint %u: %s %s at frame %u%s\n", function, endpoint,
                 isochronous ? "an isochronous packet" : "a transfer", code == stall ? "stalled" : "got no answer",
                 frame_number, failures_said == 16 ? " (no more said)" : "");
}

void core::write_done_queue(const memory &m) {
    // Bit 0 tells the host that other interrupt causes are pending as well.
    const u32 others = interrupt_status & interrupt_enable & ~writeback_done_head & 0x7fffffffu;
    const u32 head = done_head | (others ? 1u : 0u);
    if (!m.write(m.context, hcca + 0x84, &head, 4)) { fault(); return; }
    done_head = 0; done_delay = 7;
    interrupt_status |= writeback_done_head;
}

void core::run_frame(const memory &m) {
    if (!operational()) return;
    // The done queue's interrupt delay counts frame boundaries; at 0 the queue goes to the HCCA
    // once software has taken the previous one.
    if (done_head && !done_delay) {
        if (!(interrupt_status & writeback_done_head)) write_done_queue(m);
    } else if (done_delay != 7 && done_delay) --done_delay;
    if (!operational()) return;
    const u32 previous = frame_number;
    frame_number = (frame_number + 1) & 0xffff;
    if ((previous ^ frame_number) & 0x8000) interrupt_status |= frame_number_overflow;
    const u32 stamp = frame_number; // HccaFrameNumber, clearing HccaPad1 with it
    if (!m.write(m.context, hcca + 0x80, &stamp, 4)) { fault(); return; }
    interrupt_status |= start_of_frame;
    for (u8 n = 0; n < port_count; ++n) {
        auto &p = ports[n];
        if (p.reset_frames && !--p.reset_frames) {
            p.status = (p.status & ~port_reset) | port_enable | reset_change;
            interrupt_status |= root_hub_status_change;
            if (p.device) p.device->bus_reset();
        }
        if (p.device && (p.status & port_enable) && !(p.status & port_suspend)) p.device->start_of_frame();
    }
    frame_left = frame_budget;
    if (control & periodic_list_enable) {
        u32 head = 0;
        if (!m.read(m.context, hcca + (frame_number & 31) * 4, &head, 4)) { fault(); return; }
        process_list(m, head & ~15u, list::periodic, frame_left);
        if (!operational()) return;
    }
    service_lists(m);
}

void core::service_lists(const memory &m) {
    if (!operational()) return;
    if ((control & control_list_enable) && (command & control_list_filled)) {
        command &= ~control_list_filled;
        if (process_list(m, control_head, list::control, frame_left)) command |= control_list_filled;
        if (!operational()) return;
    }
    if ((control & bulk_list_enable) && (command & bulk_list_filled)) {
        command &= ~bulk_list_filled;
        if (process_list(m, bulk_head, list::bulk, frame_left)) command |= bulk_list_filled;
    }
}

// A periodic ED gets its one poll of the frame.
bool core::process_list(const memory &m, u32 address, list kind, u32 &budget) {
    bool found = false;
    for (u32 visited = 0; address && visited < 256; ++visited) {
        u32 ed[4];
        if (!m.read(m.context, address, ed, 16)) { fault(); return false; }
        const bool skip = ed[0] & (1u << 14), isochronous = ed[0] & (1u << 15);
        const auto pending = [&] { return !(ed[2] & 1) && (ed[2] & ~15u) != (ed[1] & ~15u); };
        if (isochronous) {
            // Isochronous EDs follow the interrupt EDs in the periodic list; HcControl IE lets them run.
            if (!skip && kind == list::periodic && (control & isochronous_enable) && pending() && budget) {
                found = true;
                --budget;
                if (!service_isochronous_td(m, address, ed)) return false;
            }
        } else if (!skip && pending()) {
            found = true;
            do {
                if (!budget) return found;
                --budget;
                const auto result = service_td(m, address, ed);
                if (result == outcome::fault) return false;
                if (result != outcome::retired) break;
            } while (kind != list::periodic && pending());
        }
        address = ed[3] & ~15u;
    }
    return found;
}

core::outcome core::service_td(const memory &m, u32 ed_address, u32 (&ed)[4]) {
    const u32 td_address = ed[2] & ~15u;
    u32 td[4];
    if (!m.read(m.context, td_address, td, 16)) { fault(); return outcome::fault; }
    const u8 function = static_cast<u8>(ed[0] & 0x7f), endpoint = static_cast<u8>((ed[0] >> 7) & 15);
    const u32 direction = (ed[0] >> 11) & 3, packet_size = std::clamp<u32>((ed[0] >> 16) & 0x7ff, 1, 1023);
    const u32 pid = direction == 1 || direction == 2 ? direction : (td[0] >> 19) & 3; // 0 SETUP, 1 OUT, 2 IN
    // CBP to BE, crossing at most one page boundary: past the first page the buffer continues
    // at the start of BE's page. A zero CBP is a zero-length transfer.
    const u32 cbp = td[1], be = td[3];
    const bool same_page = !((cbp ^ be) & ~0xfffu);
    const u32 first_page = cbp ? 0x1000 - (cbp & 0xfff) : 0;
    const u32 length = !cbp ? 0 : same_page ? be - cbp + 1 : first_page + (be & 0xfff) + 1;
    const auto at = [&](u32 offset) { return offset < first_page ? cbp + offset : (be & ~0xfffu) + (offset - first_page); };
    const auto move = [&](u32 offset, u8 *data, u32 size, bool to_memory) {
        while (size) {
            const u32 address = at(offset), run = std::min(size, 0x1000 - (address & 0xfff));
            if (!(to_memory ? m.write(m.context, address, data, run) : m.read(m.context, address, data, run))) return false;
            offset += run; data += run; size -= run;
        }
        return true;
    };
    bool toggle = (td[0] & (1u << 25)) ? (td[0] >> 24) & 1 : (ed[2] >> 1) & 1;
    u32 done = 0, code = no_error;
    bool retire = false;
    device *target = find(function);
    if (!target || pid == 3 || (cbp && same_page && be < cbp)) {
        code = device_not_responding; retire = true;
    } else if (pid == 0) {
        std::array<u8, 8> request{};
        if (length != 8) { code = stall; retire = true; }
        else {
            if (!move(0, request.data(), 8, false)) { fault(); return outcome::fault; }
            u32 count = 0;
            const auto answer = target->transaction(token::setup, endpoint, request, count);
            if (answer == handshake::stall) { code = stall; retire = true; }
            else if (answer == handshake::ack) { done = 8; toggle = !toggle; retire = true; }
        }
    } else {
        const bool in = pid == 2;
        std::array<u8, 1023> packet;
        for (;;) {
            const u32 size = std::min(packet_size, length - done);
            u32 count = 0;
            if (!in && !move(done, packet.data(), size, false)) { fault(); return outcome::fault; }
            const auto answer = target->transaction(in ? token::in : token::out, endpoint,
                                                  std::span<u8>(packet.data(), size), count);
            if (answer == handshake::nak) break;
            if (answer == handshake::stall) { code = stall; retire = true; break; }
            if (!in) count = size;
            if (in && count && !move(done, packet.data(), count, true)) { fault(); return outcome::fault; }
            done += count; toggle = !toggle;
            // A short packet ends the transfer: an error unless the TD allows a short buffer.
            if (in && count < size) {
                if (!(td[0] & (1u << 18))) code = data_underrun;
                retire = true; break;
            }
            if (done == length) { retire = true; break; }
        }
    }
    const u32 toggle_bits = (2u | static_cast<u32>(toggle)) << 24;
    if (!retire) {
        if (done) {
            td[0] = (td[0] & ~(3u << 24)) | toggle_bits;
            td[1] = at(done);
            if (!m.write(m.context, td_address, td, 8)) { fault(); return outcome::fault; }
        }
        return outcome::nak;
    }
    const bool error = code != no_error;
    if (error && endpoint && (code == stall || code == device_not_responding)) say_failure(function, endpoint, code, false);
    td[0] = (td[0] & ~((15u << 28) | (3u << 26) | (3u << 24))) | (code << 28) | toggle_bits;
    td[1] = done == length ? 0 : at(done);
    const u32 next = td[2] & ~15u;
    td[2] = done_head;
    if (!m.write(m.context, td_address, td, 12)) { fault(); return outcome::fault; }
    done_head = td_address;
    // An error reaches the host at the frame's end whatever the TD's interrupt delay: its ED is
    // halted, and nothing more on it will retire until software sees why.
    done_delay = error ? 0 : static_cast<u8>(std::min<u32>(done_delay, (td[0] >> 21) & 7));
    ed[2] = next | (toggle ? 2u : 0u) | (error ? 1u : 0u);
    if (!m.write(m.context, ed_address + 8, &ed[2], 4)) { fault(); return outcome::fault; }
    return error ? outcome::halted : outcome::retired;
}
// An isochronous TD (32 bytes): StartingFrame and FrameCount (packets - 1) in its first dword, the buffer's first
// page (BP0) and its last byte (BE), and eight 16-bit offsets, one a packet, which become the packets' status words
// (PSW: condition code and, IN, the size received) as the packets go. Offsets are 13 bits: the low 12 a byte in
// BP0's page or, with bit 12, in BE's, so a buffer spans two pages that need not be adjacent. A packet runs from its
// offset to the byte before the next packet's, the last to BE; one that crosses from BP0's page into BE's goes on
// at the start of BE's page (the 4K crossing). Each frame the TD at the ED's head moves the packet for this frame,
// frame - StartingFrame; a TD whose frames are past retires with DataOverrun, one whose first frame has not come
// waits. The last packet retires it.
bool core::service_isochronous_td(const memory &m, u32 ed_address, u32 (&ed)[4]) {
    const u32 td_address = ed[2] & ~31u;
    u32 td[8];
    if (!m.read(m.context, td_address, td, 32)) { fault(); return false; }
    const u8 function = static_cast<u8>(ed[0] & 0x7f), endpoint = static_cast<u8>((ed[0] >> 7) & 15);
    const bool in = ((ed[0] >> 11) & 3) == 2;
    const u32 packet_limit = std::clamp<u32>((ed[0] >> 16) & 0x7ff, 1, 1023);
    const u32 frames = ((td[0] >> 24) & 7) + 1;
    const i16 relative = static_cast<i16>(static_cast<u16>(frame_number - (td[0] & 0xffff)));
    if (relative < 0) return true;
    const auto offset = [&](u32 n) { return static_cast<u16>(td[4 + n / 2] >> (16 * (n & 1))); };
    const auto set_status = [&](u32 n, u32 code, u32 size) {
        const u32 shift = 16 * (n & 1);
        td[4 + n / 2] = (td[4 + n / 2] & ~(0xffffu << shift)) | ((code << 12 | (size & 0x7ff)) << shift);
    };
    // The buffer's bytes as offsets: BP0's page from 0, BE's from 1000h (BE in BP0's page: all below 1000h).
    const u32 first_page = td[1] & ~0xfffu, last_page = td[3] & ~0xfffu;
    const u32 buffer_end = (td[3] & 0xfff) | (last_page != first_page ? 0x1000u : 0u);
    // `size` bytes from offset `at`, split where the buffer crosses into BE's page.
    const auto move = [&](u32 at, u8 *bytes, u32 size, bool to_memory) {
        while (size) {
            const u32 piece = at < 0x1000 ? std::min(size, 0x1000 - at) : size;
            const u32 address = (at < 0x1000 ? first_page : last_page) | (at & 0xfff);
            if (!(to_memory ? m.write(m.context, address, bytes, piece) : m.read(m.context, address, bytes, piece)))
                return false;
            at += piece;
            bytes += piece;
            size -= piece;
        }
        return true;
    };
    u32 code = no_error;
    const u32 packet = static_cast<u32>(relative);
    if (packet >= frames) {
        code = data_overrun;
    } else {
        const u32 start = offset(packet) & 0x1fffu;
        const u32 end = packet + 1 < frames ? offset(packet + 1) & 0x1fffu : buffer_end + 1;
        u32 size = end > start ? std::min(end - start, packet_limit) : 0;
        std::array<u8, 1023> data{};
        device *target = find(function);
        u32 count = 0, status = no_error;
        if (!target) {
            status = device_not_responding;
        } else if (in) {
            const auto answer = target->transaction(token::in, endpoint, std::span<u8>(data.data(), size), count);
            if (answer == handshake::stall) status = stall;
            else if (count && !move(start, data.data(), count, true)) { fault(); return false; }
            if (status == no_error && count < size) status = data_underrun;
        } else {
            if (size && !move(start, data.data(), size, false)) { fault(); return false; }
            const auto answer = target->transaction(token::out, endpoint, std::span<u8>(data.data(), size), count);
            if (answer == handshake::stall) status = stall;
        }
        if (status == stall || status == device_not_responding) say_failure(function, endpoint, status, true);
        set_status(packet, status, in ? count : 0);
        if (packet + 1 < frames) {
            if (!m.write(m.context, td_address + 16, &td[4], 16)) { fault(); return false; }
            return true;
        }
    }
    // Retired: on to the done queue with its condition code, its interrupt delay folded into the queue's.
    td[0] = (td[0] & ~(15u << 28)) | (code << 28);
    const u32 next = td[2] & ~31u;
    td[2] = done_head;
    if (!m.write(m.context, td_address, td, 32)) { fault(); return false; }
    done_head = td_address;
    done_delay = static_cast<u8>(std::min<u32>(done_delay, (td[0] >> 21) & 7));
    ed[2] = next | (ed[2] & 2);
    if (!m.write(m.context, ed_address + 8, &ed[2], 4)) { fault(); return false; }
    return true;
}
}
