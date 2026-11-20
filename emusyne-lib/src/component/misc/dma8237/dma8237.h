#pragma once

#include "helpers/int.h"

namespace DMA8237 {

struct core {
    enum class transfer_t : u8 { verify, device_to_memory, memory_to_device, invalid };

    u16 addr[4]{}, count[4]{};
    u16 base_addr[4]{}, base_count[4]{};
    u8 mode[4]{};
    u8 mask{0x0F};
    u8 status{};
    u8 software_request{};
    u8 drq{};
    u8 command{};
    u8 priority_base{};
    u8 active_channel{0xFF};
    bool flipflop{};

    void master_clear() {
        mask = 0x0F;
        status = 0;
        software_request = 0;
        command = 0;
        priority_base = 0;
        active_channel = 0xFF;
        flipflop = false;
    }

    void reset() {
        master_clear();
        drq = 0;
    }

    void write(u8 port, u8 val) {
        u8 chan = (port >> 1) & 3;
        switch (port) {
            case 0: case 2: case 4: case 6:
                if (!flipflop) base_addr[chan] = addr[chan] = (addr[chan] & 0xFF00) | val;
                else base_addr[chan] = addr[chan] = (addr[chan] & 0x00FF) | (val << 8);
                flipflop = !flipflop;
                break;
            case 1: case 3: case 5: case 7:
                if (!flipflop) base_count[chan] = count[chan] = (count[chan] & 0xFF00) | val;
                else base_count[chan] = count[chan] = (count[chan] & 0x00FF) | (val << 8);
                flipflop = !flipflop;
                break;
            case 8:
                command = val;
                if (command & 4) active_channel = 0xFF;
                break;
            case 9:
                if (val & 4) software_request |= 1 << (val & 3);
                else software_request &= ~(1 << (val & 3));
                break;
            case 10:
                if (val & 4) mask |= 1 << (val & 3);
                else mask &= ~(1 << (val & 3));
                if ((val & 4) && active_channel == (val & 3)) active_channel = 0xFF;
                break;
            case 11:
                mode[val & 3] = val;
                if (active_channel == (val & 3)) active_channel = 0xFF;
                break;
            case 12: flipflop = false; break;
            case 13: master_clear(); break;
            case 14: mask = 0; break;
            case 15:
                mask = val & 0x0F;
                if (active_channel != 0xFF && (mask & (1 << active_channel)))
                    active_channel = 0xFF;
                break;
            default: break;
        }
    }

    u8 read(u8 port) {
        u8 chan = (port >> 1) & 3;
        u8 v = 0xFF;
        switch (port) {
            case 0: case 2: case 4: case 6:
                v = flipflop ? addr[chan] >> 8 : addr[chan] & 0xFF;
                flipflop = !flipflop;
                break;
            case 1: case 3: case 5: case 7:
                v = flipflop ? count[chan] >> 8 : count[chan] & 0xFF;
                flipflop = !flipflop;
                break;
            case 8:
                v = static_cast<u8>((pending_requests() << 4) | (status & 0x0F));
                status &= 0xF0;
                break;
            default: break;
        }
        return v;
    }

    void set_drq(u8 channel, bool state) {
        const u8 bit = 1 << (channel & 3);
        if (state) drq |= bit;
        else {
            drq &= ~bit;
            const u8 ch = channel & 3;
            if (active_channel == ch && ((mode[ch] >> 6) & 3) == 0)
                active_channel = 0xFF;
        }
    }

    [[nodiscard]] u8 pending_requests() const {
        return static_cast<u8>(software_request | drq);
    }

    [[nodiscard]] transfer_t transfer_type(u8 channel) const {
        return static_cast<transfer_t>((mode[channel & 3] >> 2) & 3);
    }

    [[nodiscard]] u8 selected_channel() const {
        if (command & 4) return 0xFF;
        if (active_channel != 0xFF) return active_channel;
        const u8 pending = pending_requests() & ~mask;
        for (u8 priority = 0; priority < 4; priority++) {
            const u8 channel = (priority_base + priority) & 3;
            if (pending & (1 << channel)) return channel;
        }
        return 0xFF;
    }

    [[nodiscard]] bool ready(u8 channel, bool device_to_memory) {
        const u8 ch = channel & 3;
        if (selected_channel() != ch || ((mode[ch] >> 6) & 3) == 3) return false;
        const transfer_t expected = device_to_memory ? transfer_t::device_to_memory
                                                     : transfer_t::memory_to_device;
        if (transfer_type(ch) != expected) return false;
        if (((mode[ch] >> 6) & 3) == 2) active_channel = ch; // block mode owns the bus until EOP
        return true;
    }

    bool advance(u8 channel) {
        const u8 ch = channel & 3;
        if (mode[ch] & 0x20) addr[ch]--;
        else addr[ch]++;
        const bool terminal = count[ch] == 0;
        count[ch]--;
        if (terminal) {
            status |= 1 << ch;
            software_request &= ~(1 << ch);
            if (mode[ch] & 0x10) {
                addr[ch] = base_addr[ch];
                count[ch] = base_count[ch];
            } else {
                mask |= 1 << ch;
            }
        }
        if (command & 0x10) priority_base = (ch + 1) & 3;
        const u8 transfer_mode = (mode[ch] >> 6) & 3;
        if (terminal || transfer_mode == 1 ||
            (transfer_mode == 0 && !(pending_requests() & (1 << ch))))
            active_channel = 0xFF;
        return terminal;
    }

    void external_eop(u8 channel) {
        const u8 ch = channel & 3;
        status |= 1 << ch;
        software_request &= ~(1 << ch);
        if (mode[ch] & 0x10) {
            addr[ch] = base_addr[ch];
            count[ch] = base_count[ch];
        } else {
            mask |= 1 << ch;
        }
        active_channel = 0xFF;
    }
};

} // namespace DMA8237
