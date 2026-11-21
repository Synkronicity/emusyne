#pragma once
#include "helpers/int.h"

namespace XBOX::USB {
struct pci_config {
    u32 memory_bar{}, boot_control50{};
    u16 command{};
    // BIOS RAM testing uses this byte as scratch before kernel USB setup.
    u8 interrupt_line{};
    bool profile_read{}, control50_written{};
    bool read(u8 unit, u8 offset, u32 &value) {
        if (offset >= 0x40) profile_read = true;
        switch (offset) {
            case 0x00: value = 0x01c210de; return true;
            case 0x04: value = 0x00b00000 | command; return true;
            case 0x08: value = 0x0c0310b1; return true;
            case 0x10: value = memory_bar; return true;
            case 0x34: value = 0x44; return true;
            case 0x3c: value = 0x01030100 | interrupt_line; return true;
            case 0x44: value = 0xda020001; return true;
            case 0x4c: value = 2 + unit; return true;
            case 0x50: value = boot_control50; return true;
            default: value = 0; return true;
        }
    }

    bool write(u8 unit, u8 offset, u32 value, u32 mask) {
        const auto merge = [&](u32 old) { return (old & ~mask) | (value & mask); };
        switch (offset) {
            case 0x00: case 0x08: case 0x0c: case 0x34: case 0x44: return true;
            case 0x04:
                if (value & mask & 0xfff8) return false;
                command = merge(command) & 6; // no I/O BAR/decoder
                return true;
            case 0x10: memory_bar = merge(memory_bar) & 0xfffff000; return true;
            case 0x14: case 0x18: case 0x1c: case 0x20: case 0x24:
            case 0x28: case 0x2c: case 0x30: case 0x38: return true;
            case 0x3c: interrupt_line = merge(interrupt_line); return true;
            case 0x4c: return (value & mask) == ((2u + unit) & mask);
            case 0x50: {
                const u32 next = merge(boot_control50);
                // Firmware and hardware readback agree on these settings.
                if (next && next != (unit ? 0x30u : 0x0fu)) return false;
                boot_control50 = next;
                control50_written = true;
                return true;
            }
            default: return offset >= 0x40 && !(value & mask);
        }
    }
};
}
