#pragma once

#include "helpers/int.h"
#include <cstddef>

namespace MC146818 {

// RTC + 128 bytes CMOS, ports 70h/71h. PIIX4E can add an independent upper 128-byte bank at
// 72h/73h. Time/date live in the lower battery-backed array, regs 0-9, binary or BCD.
struct core {
    u8 ram_internal[256]{};
    u8 *ram{ram_internal};
    std::size_t ram_size{sizeof(ram_internal)};
    bool *persistent_dirty{};
    u8 index{};
    u8 extended_index{};
    bool nmi_disabled{true}; // port 70h/72h bit 7 is one shared NMI latch
    bool uip{}; // update-in-progress (reg 0x0A bit 7)

    void mark_dirty() {
        if (persistent_dirty) *persistent_dirty = true;
    }

    void reset() {
        index = 0;
        extended_index = 0;
        nmi_disabled = true;
        uip = false;
        ram[0x0C] = 0;
        ram[0x0A] = 0x26; // divider on, 1024Hz rate
        ram[0x0B] = 0x02; // 24h mode, BCD
        ram[0x0D] = 0x80; // battery good
        mark_dirty();
    }

    void bind_ram(u8 *p, bool *dirty = nullptr, std::size_t bytes = 128) {
        if (!p || bytes < 128) return;
        if (ram == p) {
            persistent_dirty = dirty;
            ram_size = bytes;
            return;
        }
        ram = p;
        ram_size = bytes;
        persistent_dirty = dirty;
        if (ram[0x0A] == 0) { // chip defaults; BIOS will see bad checksum + init
            ram[0x0A] = 0x26;
            ram[0x0B] = 0x02;
            mark_dirty();
        }
        if (ram[0x0D] != 0x80) {
            ram[0x0D] = 0x80; // battery good
            mark_dirty();
        }
    }

    // Reset pin effects preserve battery-backed calendar/configuration.
    void reset_control() {
        index = 0;
        extended_index = 0;
        nmi_disabled = true;
        ram[0x0B] &= ~0x78;
        ram[0x0C] = 0;
        mark_dirty();
    }

    [[nodiscard]] bool irq_active() const { return (ram[0x0C] & ram[0x0B] & 0x70) != 0; }
    void periodic_tick() { ram[0x0C] |= 0x40; }
    [[nodiscard]] u8 decode(u8 value) const {
        return (ram[0x0B] & 4) ? value : (value >> 4) * 10 + (value & 15);
    }

    [[nodiscard]] u8 encode(u8 value) const {
        return (ram[0x0B] & 4) ? value : (value / 10) * 16 + value % 10;
    }

    [[nodiscard]] u8 hour() const {
        const u8 h = decode(ram[4] & 0x7f);
        return (ram[0x0B] & 2) ? h : h % 12 + ((ram[4] & 0x80) ? 12 : 0);
    }

    void set_hour(u8 h) {
        ram[4] = (ram[0x0B] & 2) ? encode(h) :
            encode(h % 12 ? h % 12 : 12) | (h >= 12 ? 0x80 : 0);
    }

    void tick_second() {
        if (ram[0x0B] & 0x80) return;
        mark_dirty();
        u8 second = decode(ram[0]) + 1;
        if (second >= 60) {
            second = 0;
            u8 minute = decode(ram[2]) + 1;
            if (minute >= 60) {
                minute = 0;
                u8 h = hour() + 1;
                if (h >= 24) {
                    h = 0;
                    ram[6] = encode(decode(ram[6]) % 7 + 1);
                    u8 month = decode(ram[8]), year = decode(ram[9]);
                    // Invalid calendar programming has no portable hardware result.
                    if (month < 1 || month > 12) month = 1;
                    static constexpr u8 days[]{31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
                    const u8 last = days[month - 1] + (month == 2 && year % 4 == 0);
                    u8 day = decode(ram[7]) + 1;
                    if (day > last) {
                        day = 1;
                        if (++month > 12) { month = 1; year = (year + 1) % 100; }
                    }
                    ram[7] = encode(day); ram[8] = encode(month); ram[9] = encode(year);
                }
                set_hour(h);
            }
            ram[2] = encode(minute);
        }
        ram[0] = encode(second);
        ram[0x0C] |= 0x10;
        bool alarm = true;
        for (u8 address = 1; address <= 5; address += 2)
            alarm &= (ram[address] & 0xc0) == 0xc0 || ram[address] == ram[address - 1];
        if (alarm) ram[0x0C] |= 0x20;
    }

    // A chip that takes an eight-bit index (the Xbox MCPX's 72h) reaches all 256 bytes through
    // the one data port; bit 7 addresses rather than masking NMI.
    void select(u8 full_index) { index = full_index; }

    void write(u8 port, u8 val) {
        if (!port) { index = val & 0x7f; nmi_disabled = (val & 0x80) != 0; return; }
        if (index >= ram_size) return;
        if (index == 0x0C || index == 0x0D) return;
        if (index == 0x0A) val &= 0x7f;
        if (index == 0x0B && (val & 0x80)) { val &= ~0x10; uip = false; }
        if (ram[index] != val) mark_dirty();
        ram[index] = val;
    }

    u8 read(u8 port) {
        if (!port) return index;
        if (index >= ram_size) return 0xff;
        if (index == 0x0A) return (ram[0x0A] & 0x7f) | (uip && !(ram[0x0B] & 0x80) ? 0x80 : 0);
        if (index == 0x0C) {
            const u8 result = (ram[0x0C] & 0x70) | (irq_active() ? 0x80 : 0);
            ram[0x0C] = 0;
            return result;
        }
        if (index == 0x0D) return ram[0x0D] & 0x80;
        return ram[index];
    }

    // BX6/PIIX4E decodes 72h/73h as the upper bank only when RTCCFG.CBh
    // bit 2 is enabled. Otherwise those ports alias 70h/71h.
    void write_banked(u8 port, u8 val, bool upper_enabled) {
        if ((port & 2) && upper_enabled) {
            if (!(port & 1)) {
                extended_index = val & 0x7f;
                nmi_disabled = (val & 0x80) != 0;
            } else if (ram_size >= 256 && ram[128 + extended_index] != val) {
                ram[128 + extended_index] = val;
                mark_dirty();
            }
            return;
        }
        write(port & 1, val);
    }

    [[nodiscard]] u8 read_banked(u8 port, bool upper_enabled) {
        if ((port & 2) && upper_enabled) {
            if (!(port & 1)) return 0xff; // 72h is a write-only index port
            return ram_size >= 256 ? ram[128 + extended_index] : 0xff;
        }
        return read(port & 1);
    }
};

} // namespace MC146818
