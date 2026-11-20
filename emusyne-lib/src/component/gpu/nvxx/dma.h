#pragma once
#include "helpers/int.h"

namespace NVxx {
// Context DMA object in instance memory, NV04 format. Word 0: class (bits 0-11), page table
// present (12), linear page entry (13), access (14-15: read-write, read-only, write-only),
// target (16-17) and adjust (20-31, the low address bits). Word 1: inclusive limit. From word 2:
// page table entries holding the frame in bits 12-31 and writability in bit 1; a linear object's
// first entry covers the whole object, otherwise there is one entry per 4 KiB page.
enum class dma_target : u8 { local, local_tiled, pci, agp };
enum class dma_access : u8 { read_write, read_only, write_only, reserved };
struct dma_object {
    u32 instance{}, cls{}, limit{}, adjust{};
    dma_target target{};
    dma_access access{};
    bool page_table{}, linear{};
};
// Local targets address the chip's own memory (VRAM, or the Xbox's shared
// RAM); PCI and AGP targets are bus addresses the board resolves.
struct dma_address {
    dma_target target{};
    u32 address{};
};
}
