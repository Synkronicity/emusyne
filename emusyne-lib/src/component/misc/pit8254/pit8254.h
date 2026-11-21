#pragma once

#include "helpers/int.h"
#include <algorithm>
#include <limits>

namespace PIT8254 {

struct CHANNEL {
    u16 reload{}, latched_count{};
    u32 count{}, active_reload{}, phase_left{};
    u8 mode{}, access{}, control{}, write_low{}, latched_status{};
    bool gate{true}, out{}, armed{}, configured{};
    bool write_high{}, read_high{}, latched{}, status_latched{};
    bool null_count{true}, valid_reload{}, pending_load{}, terminal{}, pulse_low{};
    static constexpr u32 never = std::numeric_limits<u32>::max();

    [[nodiscard]] bool bcd() const { return control & 1; }
    [[nodiscard]] u32 modulus() const { return bcd() ? 10000 : 65536; }
    [[nodiscard]] u32 period() const {
        if (!reload) return modulus();
        return bcd() ? (reload >> 12) * 1000 + ((reload >> 8) & 15) * 100 + ((reload >> 4) & 15) * 10 + (reload & 15) : reload;
    }

    [[nodiscard]] u16 counter_value() const {
        const u32 v = count % modulus();
        return bcd() ? ((v / 1000) << 12) | (((v / 100) % 10) << 8) | (((v / 10) % 10) << 4) | (v % 10) : v;
    }

    [[nodiscard]] u8 status() const { return control | (out ? 0x80 : 0) | (null_count ? 0x40 : 0); }
    void program(u8 word) {
        const bool pin = gate;
        *this = CHANNEL{}; gate = pin;
        control = word & 0x3f; access = (word >> 4) & 3;
        mode = (word >> 1) & 7; if (mode >= 6) mode -= 4;
        configured = true; out = mode != 0;
    }

    void write_count(u8 value) {
        if (!configured || !access) return;
        if (access == 3 && !write_high) {
            write_low = value; write_high = true;
            if (mode == 0) { armed = false; pending_load = false; out = false; }
            return;
        }
        reload = access == 1 ? value : access == 2 ? static_cast<u16>(value) << 8 : static_cast<u16>(value) << 8 | write_low;
        write_high = false; valid_reload = true; null_count = true;
        if (mode == 0) out = false;
        if (mode == 0 || mode == 4 || ((mode == 2 || mode == 3) && !armed)) pending_load = true;
    }

    void latch() {
        if (!latched) { latched_count = counter_value(); latched = true; }
    }

    void latch_status() {
        if (!status_latched) { latched_status = status(); status_latched = true; }
    }

    u8 read_count() {
        if (status_latched) { status_latched = false; return latched_status; }
        const u16 value = latched ? latched_count : counter_value();
        if (access == 1) { latched = false; return value; }
        if (access == 2) { latched = false; return value >> 8; }
        const u8 result = read_high ? value >> 8 : value;
        read_high = !read_high; if (!read_high) latched = false;
        return result;
    }

    void set_gate(bool value) {
        const bool rising = value && !gate;
        gate = value;
        if ((mode == 2 || mode == 3) && !gate) out = true;
        if (rising && valid_reload && (mode == 1 || mode == 2 || mode == 3 || mode == 5)) pending_load = true;
    }

    void load(bool high = true) {
        active_reload = period(); null_count = false; armed = true; pending_load = false; terminal = false; pulse_low = false;
        count = active_reload;
        if (mode == 3) {
            // Intel 8254 odd-count sequence loads N-1, then decrements by two.
            // The high half has one extra clock at zero before falling.
            out = high; count &= ~1u;
            phase_left = std::max(1u, (active_reload + (out ? 1 : 0)) / 2);
        } else if (mode == 1) out = false;
        else if (mode != 0) out = true;
    }

    [[nodiscard]] bool clock_enabled() const { return gate || mode == 1 || mode == 5; }
    [[nodiscard]] u32 next_transition() const {
        if (pending_load) return 1;
        if (!armed) return never;
        if (pulse_low) return 1;
        if (!clock_enabled() || terminal) return never;
        if (mode == 2) return out ? std::max(1u, count - 1) : 1;
        if (mode == 3) return phase_left;
        return std::max(1u, count);
    }

    u64 tick(u64 clocks) {
        u64 edges = 0;
        while (clocks) {
            const bool previous = out;
            if (pending_load) { load(); --clocks; edges += !previous && out; continue; }
            if (!armed) break;
            if (pulse_low) {
                pulse_low = false; out = true; terminal = true;
                count = (count + modulus() - 1) % modulus(); --clocks; edges += !previous; continue;
            }
            if (!clock_enabled()) break;
            if (terminal) { count = (count + modulus() - clocks % modulus()) % modulus(); break; }
            if ((mode == 2 || mode == 3) && out && !null_count && active_reload >= 2 &&
                ((mode == 2 && count == active_reload) ||
                 (mode == 3 && phase_left == (active_reload + 1) / 2))) {
                edges += clocks / active_reload; clocks %= active_reload;
                if (!clocks) break;
            }
            const u32 until = next_transition();
            const u32 step = static_cast<u32>(std::min<u64>(clocks, until));
            clocks -= step;
            if (mode == 3) {
                phase_left -= step;
                count = count > 2 * step ? count - 2 * step : 0;
                if (!phase_left) load(!out);
            } else if (mode == 2) {
                if (out) { count -= std::min(count, step); if (step == until) out = false; }
                else load();
            } else {
                count -= std::min(count, step);
                if (!count) {
                    if (mode == 0 || mode == 1) { out = true; terminal = true; }
                    else { out = false; pulse_low = true; }
                }
            }
            edges += !previous && out;
        }
        return edges;
    }
};

struct core {
    CHANNEL ch[3]{};
    void reset() { for (auto &c : ch) c = CHANNEL{}; }
    void write(u8 port, u8 value) {
        if (port < 3) { ch[port].write_count(value); return; }
        const u8 selected = value >> 6;
        if (selected == 3) {
            // D3..D1 select counters high; /COUNT and /STATUS latch low.
            for (u8 n = 0; n < 3; ++n) if (value & (2u << n)) {
                if (!(value & 0x20)) ch[n].latch();
                if (!(value & 0x10)) ch[n].latch_status();
            }
        } else if (!(value & 0x30)) ch[selected].latch();
        else ch[selected].program(value);
    }

    u8 read(u8 port) { return port < 3 ? ch[port].read_count() : 0xff; }
};

} // namespace PIT8254
