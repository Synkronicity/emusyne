#pragma once
#include "helpers/int.h"

namespace XBOX::NV2A {
struct pci_config {
    u32 mmio_bar{}, ram_bar{8}, bar2{8};
    u16 command{}, cache_latency{};
    u8 interrupt_line{};
    u32 subsystem{}, legacy_decode{1};
    bool profile_read{};
    bool read(u8 offset, u32 &value) {
        if (offset >= 0x50) profile_read = true;
        switch (offset) {
            case 0x00: value = 0x02a010de; return true;
            case 0x04: value = 0x02b00000 | command; return true;
            case 0x08: value = 0x030000a1; return true;
            case 0x0c: value = cache_latency; return true;
            case 0x10: value = mmio_bar; return true;
            case 0x14: value = ram_bar; return true;
            case 0x18: value = bar2; return true;
            case 0x2c: case 0x40: value = subsystem; return true;
            case 0x34: value = 0x60; return true;
            case 0x3c: value = 0x01050100 | interrupt_line; return true;
            case 0x54: value = legacy_decode; return true;
            case 0x58: value = 0x0023d6ce; return true;
            case 0x5c: value = 0xf; return true;
            case 0x60: value = 0x00024401; return true; // PM -> AGP capability44
            case 0x80: value = 0x2b16d065; return true;
            default: value = 0; return true;
        }
    }

    bool write(u8 offset, u32 value, u32 mask, u32 framebuffer_size) {
        const auto merge = [&](u32 old) { return (old & ~mask) | (value & mask); };
        switch (offset) {
            case 0x00: case 0x08: case 0x2c: case 0x34: case 0x60: return true;
            case 0x04:
                if (value & mask & 0xfff8) return false;
                command = merge(command) & 7;
                return true;
            case 0x0c: cache_latency = merge(cache_latency); return true;
            case 0x10: mmio_bar = merge(mmio_bar) & 0xff000000; return true;
            case 0x14: ram_bar = (merge(ram_bar) & ~(framebuffer_size - 1)) | 8; return true;
            case 0x18: bar2 = (merge(bar2) & 0xfff80000) | 8; return true;
            case 0x1c: case 0x20: case 0x24: case 0x28: case 0x30: case 0x38: return true;
            case 0x3c: interrupt_line = merge(interrupt_line); return true;
            case 0x40: subsystem = merge(subsystem); return true;
            case 0x54:
                if (merge(legacy_decode) & ~1u) return false;
                legacy_decode = merge(legacy_decode);
                return true;
            default: {
                u32 previous;
                read(offset, previous);
                return (value & mask) == (previous & mask);
            }
        }
    }
};
}
