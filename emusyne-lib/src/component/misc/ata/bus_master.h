#pragma once
#include "component/misc/ata/ata.h"
#include "helpers/int.h"

// An IDE bus master (SFF-8038i, "Bus Master Programming Interface for IDE ATA Controllers"): the DMA
// engine of a PCI IDE or SATA controller in its legacy mode. Three registers, at offsets 0, 2 and 4:
//   command: bit 0 start/stop, bit 3 the direction (1: the device writes memory);
//   status:  bit 0 active, bit 1 error and bit 2 interrupt (each cleared by writing 1), bits 5-6
//            "drive DMA capable", kept as written;
//   table:   the physical address of the PRD table, dword-aligned.
// The PRD table is 8-byte entries, little-endian: a physical address (even) and a byte count in bits
// 0-15 (0 meaning 64 KB) with bit 31 marking the last. A region may not cross a 64 KB boundary.
//
// Machine-independent: the machine reaches its memory through `memory`. The original Xbox's IDE
// controller (system/xbox/xbox_ide.cpp) has the same rules inline; it can move onto this.
namespace ATA {

struct bus_master {
    u8 command{}, status{};
    u32 table{};

    void reset() { command = status = 0; table = 0; }

    // A byte register at `offset` (0-7).
    u8 read8(u32 offset) const;
    void write8(u32 offset, u8 value);

    // The drive's interrupt line, sampled: a rising edge sets the interrupt bit.
    void note_irq(bool level) {
        if (level && !last_irq) status |= 4;
        last_irq = level;
    }

    struct memory {
        void *context{};
        // Physical memory: false where `bytes` at `address` are not memory the engine can reach.
        bool (*read)(void *context, u64 address, u8 *out, u32 bytes){};
        bool (*write)(void *context, u64 address, const u8 *in, u32 bytes){};
    };
    enum class outcome : u8 { idle, moved, error };
    // Moves what the drive has staged (dma_data from dma_position on) through the PRD table, and
    // tells the drive. Idle when the engine is stopped or the drive has nothing; error (status bit
    // 1, active cleared) for a bad table, a direction that disagrees with the drive's, or memory the
    // engine cannot reach.
    outcome transfer(core &drive, const memory &mem);

private:
    bool last_irq{};
};

} // namespace ATA
