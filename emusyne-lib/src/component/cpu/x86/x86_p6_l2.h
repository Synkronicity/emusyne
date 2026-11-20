#pragma once

#include <array>
#include <vector>
#include "helpers/int.h"

namespace X86 {

// Pentium II backside-L2 configuration MSRs. Intel SDM 253669, Table B-11: BBL_CR_D0..D3, ADDR,
// DECC, CTL, TRIG, BUSY, CTL3. Intel PII 450 datasheet 243657-002: 512 KiB at half core speed.
struct p6_l2_state {
    struct line {
        std::array<u64, 4> data{};
        u64 ecc{};
        u32 tag{};
        u8 state{}; // MESI encoding returned by the cache diagnostic port.
        bool operator==(const line &) const = default;
    };

    static constexpr u32 physical_bytes = 512u * 1024;
    static constexpr u32 ways = 4;
    static constexpr u32 line_bytes = 32;
    static constexpr u32 sets_per_way = physical_bytes / ways / line_bytes;
    static constexpr u32 physical_status = (3u << 20) | (2u << 9);
    static constexpr u32 initial_control = (2u << 13); // 512 KiB per bank, disabled
    static constexpr u32 writable_ctl3 = (7u << 20) | (1u << 18) |
        (31u << 13) | (1u << 8) | (1u << 7) | (1u << 6) |
        (1u << 5) | (15u << 1) | 1u;
    static constexpr u32 readonly_ctl3 = (1u << 25) | (1u << 23) |
        (3u << 11) | (3u << 9);

    bool present{};
    u32 ctl3{};
    std::array<u64, 4> data{};
    u64 address{}, ecc{}, control{};
    std::array<u8, 8> cache_control{};
    std::vector<line> lines;

    void configure_pentium2_512k() {
        present = true;
        reset();
    }

    void reset() {
        ctl3 = present ? physical_status | initial_control : 0;
        data = {};
        address = ecc = control = 0;
        cache_control = {};
        if (present) {
            // Award's CR2 low bits count externally addressable SRAM devices,
            // independently of CTL3's documented 4-way associativity.
            cache_control[2] = 3;
            cache_control[3] = 3;
        }
        lines.clear();
    }

    [[nodiscard]] bool read(u32 index, u64 &out) const {
        if (!present) return false;
        if (index >= 0x88 && index <= 0x8b) out = data[index - 0x88];
        else switch (index) {
            case 0x116: out = address; break;
            case 0x118: out = ecc; break;
            case 0x119: out = control; break;
            case 0x11b: out = 0; break;
            case 0x11e: out = ctl3; break;
            default: return false;
        }
        return true;
    }

    [[nodiscard]] bool write(u32 index, u64 value) {
        if (!present) return false;
        if (index >= 0x88 && index <= 0x8b) {
            data[index - 0x88] = value;
            return true;
        }
        switch (index) {
            case 0x116:
                // Table B-11 labels [63:32] and [2:0] reserved, while its
                // prose calls the address [35:3]. This 4 GiB cartridge uses
                // the 32-bit address form; CR selection is in bits [7:5].
                if ((value >> 32) || (value & 7)) return false;
                address = value;
                return true;
            case 0x118:
                // Four eight-bit ECC codes correspond to the four 64-bit data
                // chunks. Award tests a 32-bit pattern through this register.
                ecc = value;
                return true;
            case 0x119:
                if (value >> 22) return false;
                control = value;
                return true;
            case 0x11a:
                if (value) return false; // Trigger is write-only with data 0.
                return trigger();
            case 0x11e: {
                constexpr u64 recognized = static_cast<u64>(writable_ctl3 | readonly_ctl3);
                if (value & ~recognized) return false;
                const u32 size = (static_cast<u32>(value) >> 13) & 31u;
                if (size && (size & (size - 1))) return false;
                ctl3 = (ctl3 & readonly_ctl3) |
                    (static_cast<u32>(value) & writable_ctl3);
                return true;
            }
            default: return false;
        }
    }

    bool operator==(const p6_l2_state &) const = default;

private:
    [[nodiscard]] u32 selected_line() const {
        const u32 way = static_cast<u32>((control >> 8) & 3u);
        const u32 set = static_cast<u32>(address >> 5) & (sets_per_way - 1);
        return way * sets_per_way + set;
    }

    [[nodiscard]] bool trigger() {
        const u32 command = static_cast<u32>(control) & 31u;
        if (command == 2 || command == 3) {
            const u32 reg = static_cast<u32>(address >> 5) & 7u;
            if (command == 2) {
                address = (address & ~(0xffull << 21)) |
                    (static_cast<u64>(cache_control[reg]) << 21);
            } else {
                cache_control[reg] = static_cast<u8>(address >> 21);
            }
            return true;
        }
        if ((command & 0x1c) == 0x1c || command == 0x0e) {
            if (lines.empty()) lines.resize(physical_bytes / line_bytes);
            auto &entry = lines[selected_line()];
            const u32 way = static_cast<u32>((control >> 8) & 3u);
            if ((command & 0x1c) == 0x1c) {
                entry.data = data;
                entry.ecc = ecc;
                entry.tag = static_cast<u32>(address >> 17);
                // Intel Table B-11 spells TWW as `111 + MESI encode` in CTL[4:0],
                // distinct from CTL[6:5]'s separately documented state-to-L2 field.
                entry.state = static_cast<u8>(command & 3u);
            } else {
                data = entry.data;
                ecc = entry.ecc;
                // CTL is both command input and lookup response. The read
                // reports the selected line's MESI state and way. Data is
                // available to diagnostics even for an invalid tag.
                constexpr u64 response_mask = (1ull << 17) |
                    (3ull << 14) | (3ull << 10);
                const bool hit = entry.state != 0 &&
                    entry.tag == static_cast<u32>(address >> 17);
                control = (control & ~response_mask) |
                    (hit ? (1ull << 17) : 0) |
                    (static_cast<u64>(entry.state) << 14) |
                    (static_cast<u64>(way) << 10);
            }
            return true;
        }
        return false;
    }
};

} // namespace X86
