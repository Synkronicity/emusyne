#pragma once
#include "helpers/int.h"

namespace XBOX::IDE {
struct pci_config {
    u32 dma_bar{1};
    u16 command{}, dma_fault_status{};
    u8 interrupt_line{}, channels{};
    u32 data_timing{}, command_timing{}, udma_timing{};
    bool profile_read{};

    bool read(u8 offset, u32 &value) {
        if (offset >= 0x40) profile_read = true;
        switch (offset) {
            case 0x00: value = 0x01bc10de; return true;
            case 0x04: value = (static_cast<u32>(0x00b0 | dma_fault_status) << 16) | command; return true;
            case 0x08: value = 0x01018ab1; return true;
            case 0x20: value = dma_bar; return true;
            case 0x34: value = 0x44; return true;
            case 0x3c: value = 0x01030000 | interrupt_line; return true;
            case 0x44: value = 0x00020001; return true; // PM v2, no PME/D1/D2
            case 0x4c: value = 0x00000900; return true;
            case 0x50: value = channels; return true;
            case 0x58: value = data_timing; return true;
            case 0x5c: value = command_timing; return true;
            case 0x60: value = udma_timing; return true;
            default: value = 0; return true;
        }
    }

    bool write(u8 offset, u32 value, u32 mask) {
        const auto merge = [&](u32 old) { return (old & ~mask) | (value & mask); };
        switch (offset) {
            case 0x00: case 0x0c: case 0x34: case 0x44: return true;
            case 0x04:
                if (value & mask & 0xfffa) return false;
                command = merge(command) & 5;
                dma_fault_status &= ~static_cast<u16>((value & mask) >> 16);
                return true;
            case 0x08: return !(value & mask & 0x500);
            case 0x20: dma_bar = (merge(dma_bar) & 0xfffffff0) | 1; return true;
            case 0x3c: interrupt_line = merge(interrupt_line); return true;
            case 0x10: case 0x14: case 0x18: case 0x1c: case 0x24:
            case 0x28: case 0x2c: case 0x30: case 0x38: return true;
            case 0x40: case 0x48: case 0x54:
                return !(value & mask);
            case 0x4c: return (value & mask) == (0x900u & mask);
            case 0x50:
                if (value & mask & ~3u) return false;
                channels = merge(channels);
                return true;
            case 0x58: data_timing = merge(data_timing); return true;
            case 0x5c:
                if (value & mask & 0xff00) return false; // reserved byte5D
                command_timing = merge(command_timing);
                return true;
            case 0x60:
                if (value & mask & ~0xc7c7c7c7u) return false;
                udma_timing = merge(udma_timing);
                return true;
            // The kernel restores its full configuration snapshot.
            default: return offset >= 0x64 && !(value & mask);
        }
    }
};
}
