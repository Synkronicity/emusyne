#pragma once
#include "helpers/int.h"

namespace XBOX::AGP {
struct port {
    u32 command{}; // specified zero reset (AGP 2.0 section 6.1.10)
    static constexpr u32 status(bool master) { return master ? 0x1f000017 : 0x1f000217; }
    bool write(bool master, u32 value, u32 mask) {
        // Reserved/unimplemented fields read zero. Target RQ_DEPTH is reserved;
        // the GPU lacks SBA and both ports lack >4GiB addressing.
        const u32 writable = master ? 0xff000117 : 0x00000317;
        const u32 next = ((command & ~mask) | (value & mask)) & writable;
        const u32 rate = next & 7;
        // Invalid enabled configurations have unspecified hardware behavior.
        if ((next & 0x100) && (!rate || (rate & (rate - 1)) || (master && (next >> 24) > 31))) return false;
        command = next;
        return true;
    }
};
struct bridge {
    u32 buses{}, memory{0x0000fff0}, prefetch{0x0000fff0};
    u16 command{}, io_range{0x00f0}, cache_latency{};
    u8 interrupt_line{}, bridge_control{};
    u32 boot_control_4c{};
    bool profile_read{};
    bool read(u8 offset, u32 &value) {
        if (offset >= 0x40) profile_read = true;
        switch (offset) {
            case 0x00: value = 0x01b710de; return true;
            case 0x04: value = 0x02200000 | command; return true;
            case 0x08: value = 0x060400a1; return true;
            case 0x0c: value = 0x00010000 | cache_latency; return true;
            case 0x18: value = buses; return true;
            case 0x1c: value = 0x02a00000 | io_range; return true;
            case 0x20: value = memory; return true;
            case 0x24: value = prefetch; return true;
            case 0x3c: value = (static_cast<u32>(bridge_control) << 16) | interrupt_line; return true;
            case 0x40: value = 1; return true;
            case 0x44: value = 0x80000000; return true;
            case 0x48: value = 0x14; return true;
            case 0x4c: value = boot_control_4c; return true;
            case 0x54: value = 0x10000000; return true;
            // No local BAR/ROM or upper windows.
            default: value = offset >= 0x58 ? 0xffffffff : 0; return true;
        }
    }

    bool write(u8 offset, u32 value, u32 mask) {
        const auto merge = [&](u32 old) { return (old & ~mask) | (value & mask); };
        switch (offset) {
            case 0x00: case 0x08: return true;
            case 0x04:
                if (value & mask & 0xfff8) return false;
                command = merge(command) & 7;
                return true;
            case 0x0c:
                cache_latency = merge(cache_latency);
                return true;
            case 0x10: case 0x14: case 0x28: case 0x2c: case 0x30:
            case 0x34: case 0x38: return true;
            case 0x18: buses = merge(buses); return true;
            case 0x1c: io_range = merge(io_range) & 0xf0f0; return true;
            case 0x20: memory = merge(memory) & 0xfff0fff0; return true;
            case 0x24: prefetch = merge(prefetch) & 0xfff0fff0; return true;
            case 0x3c: {
                // Fast back-to-back is transaction timing only.
                const u32 next = merge((static_cast<u32>(bridge_control) << 16) | interrupt_line);
                if (next & 0xff7f0000) return false;
                interrupt_line = next;
                bridge_control = next >> 16;
                return true;
            }
            case 0x4c: {
                const u32 next = merge(boot_control_4c);
                if (next != 1 && next != boot_control_4c) return false;
                boot_control_4c = next;
                return true;
            }
            default: {
                u32 previous;
                read(offset, previous);
                return (value & mask) == (previous & mask);
            }
        }
    }
};
}
