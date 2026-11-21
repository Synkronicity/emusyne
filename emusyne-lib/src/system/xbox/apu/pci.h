#pragma once
#include "helpers/int.h"
#include <array>

namespace XBOX::AUDIO {
// AC-link interface and the separate DSP/voice APU.
struct aci_pci_config {
    std::array<u32, 3> bars{1, 1, 0};
    u16 command{};
    u8 interrupt_line{};
    static constexpr u32 spdif_irq_enable = 0x01000000;
    u32 control4c{0x00010106};
    bool profile_read{};
    bool read(u8 offset, u32 &value) {
        if (offset >= 0x40) profile_read = true;
        if (offset >= 0x10 && offset <= 0x18) {
            value = bars[(offset - 0x10) / 4];
            return true;
        }
        switch (offset) {
            case 0x00: value = 0x01b110de; return true;
            case 0x04: value = 0x00b00000 | command; return true;
            case 0x08: value = 0x040100b1; return true;
            case 0x0c: value = 0x00800000; return true;
            case 0x34: value = 0x44; return true;
            case 0x3c: value = 0x05020100 | interrupt_line; return true;
            case 0x44: value = 0x00020001; return true;
            case 0x4c: value = control4c; return true;
            default: value = 0; return true;
        }
    }

    bool write(u8 offset, u32 value, u32 mask) {
        const auto merge = [&](u32 old) { return (old & ~mask) | (value & mask); };
        if (offset >= 0x10 && offset <= 0x18) {
            const u8 bar = (offset - 0x10) / 4;
            const u32 address_mask = bar == 0 ? 0xffffff00 : bar == 1 ? 0xffffff80 : 0xfffff000;
            bars[bar] = (merge(bars[bar]) & address_mask) | (bar < 2 ? 1 : 0);
            return true;
        }
        switch (offset) {
            case 0x00: case 0x08: case 0x0c: case 0x34: case 0x44: return true;
            case 0x04:
                if (value & mask & 0xfff8) return false;
                command = merge(command) & 7;
                return true;
            case 0x1c: case 0x20: case 0x24: case 0x28: case 0x2c: case 0x30: case 0x38: return true;
            case 0x3c: interrupt_line = merge(interrupt_line); return true;
            case 0x4c: {
                const u32 next = merge(control4c), profile = next & ~spdif_irq_enable;
                // Other fields: settings seen in the hardware dump/Cromwell firmware.
                if (profile != 0x00010106 && profile != 0x107) return false;
                control4c = next;
                return true;
            }
            default: return offset >= 0x40 && !(value & mask);
        }
    }
};

struct apu_pci_config {
    u32 memory_bar{};
    u16 command{};
    u8 interrupt_line{};
    bool profile_read{};
    bool read(u8 offset, u32 &value) {
        if (offset >= 0x40) profile_read = true;
        switch (offset) {
            case 0x00: value = 0x01b010de; return true;
            case 0x04: value = 0x00b00000 | command; return true;
            case 0x08: value = 0x040100b1; return true;
            case 0x10: value = memory_bar; return true;
            case 0x34: value = 0x44; return true;
            case 0x3c: value = 0x0c010100 | interrupt_line; return true;
            case 0x44: value = 0x00020001; return true;
            case 0x4c: value = 0x50a; return true;
            // Hardware dump repeats this word across the vendor tail.
            default: value = offset >= 0x50 ? 0x00020001 : 0; return true;
        }
    }

    bool write(u8 offset, u32 value, u32 mask) {
        const auto merge = [&](u32 old) { return (old & ~mask) | (value & mask); };
        switch (offset) {
            case 0x00: case 0x08: case 0x0c: case 0x34: case 0x44: return true;
            case 0x04:
                if (value & mask & 0xfff8) return false;
                command = merge(command) & 6;
                return true;
            case 0x10: memory_bar = merge(memory_bar) & 0xfff80000; return true;
            case 0x14: case 0x18: case 0x1c: case 0x20: case 0x24:
            case 0x28: case 0x2c: case 0x30: case 0x38: return true;
            case 0x3c: interrupt_line = merge(interrupt_line); return true;
            case 0x4c: return (value & mask) == (0x50au & mask);
            case 0x40: case 0x48: return !(value & mask);
            default: return offset >= 0x50 && (value & mask) == (0x00020001u & mask);
        }
    }
};
}
