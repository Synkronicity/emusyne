#pragma once
#include <array>
#include <cstddef>
#include <vector>

#include "helpers/int.h"

// The Secure Flash Controller's registers behind PCI 1:8.0's BAR0 (0xEA00C000); its BAR1 is the
// flash read window (0xC8000000). The register map and commands are libxenon's
// (drivers/xenon_nand/xenon_sfcx.h and .c, documentation only): +0x00 configuration, +0x04 status,
// +0x08 command, +0x0C address, +0x10 data, +0x14 logical, +0x18 physical, +0x1C and +0x20 the DMA
// buffers' physical addresses, +0xFC a later board's eMMC flag. Registers are little-endian.
//
// The flash is the original controller's small-block part: 0x200-byte pages with 0x10 spare bytes,
// 32 pages a 16 KB block. The 4532 kernel's driver (0x80087348) issues each command with its
// interrupt enabled and finishes it in its interrupt's DPC (0x80087100), reading the page buffer
// through the data register.
//
// Only what the boot has used is modelled; any other register, command or case stops the machine.
namespace XBOX360 {

// A 0x210-byte page's ECC (spare bytes 12-15) checks against its data and spare bytes 0-11.
bool page_ecc_ok(const u8 *page);
// Writes that ECC into spare bytes 12-15 (the low six bits of byte 12, the block type, kept).
void page_ecc_set(u8 *page);

namespace SFCX {

static constexpr u32 PAGE = 0x200, SPARE = 0x10, PHYSICAL_PAGE = PAGE + SPARE, BLOCK = 0x4000;

struct core {
    // Configuration (libxenon's names): bit 0 software reset, 1 ECC decode off, 2 interrupt
    // enable, 3 write enable, bits 4-5 the flash's size on the original controller (1: 16 MB,
    // 2: 32 MB, 3: 64 MB), bits 6-9 the DMA length in pages less one, bits 17-18 the controller's
    // type (0 the original, pre-Jasper; libxenon's sfcx_init). The 4532 kernel (0x800877AC) reads
    // it, takes bits 4-5 as 1024, 2048 or 4096 blocks (0 bugchecks), and writes it back with the
    // interrupt enable set.
    static constexpr u32 CONFIG_SW_RST = 0x1, CONFIG_ECC_DIS = 0x2, CONFIG_INT_EN = 0x4, CONFIG_WP_EN = 0x8,
                         CONFIG_FLASH_SIZE = 0x30;
    u32 config{};
    // The flash's size field for the image loaded (0 where the image is no size the original
    // controller knows).
    u32 size_field{};
    // Status: bit 0 busy, 1 write/erase error, 2-4 ECC, 5 logical replacement not found, 6 bad block,
    // 7 address alignment, 8 interrupt (command complete), 9 the flash not busy (its R/B# pin), 10 not
    // write-protected (its WP# pin), 11 an illegal logical access. Commands complete at once here, so
    // it reads not busy: libxenon's erase takes exactly 0x200 as success with writes enabled, so the
    // WP# bit reads 0. The latched bits (1-8, 11) clear where a write sets them, as the kernel writes
    // back what it read and libxenon writes 0xFF (inferred: no source says).
    static constexpr u32 STATUS_LATCHED = 0x9fe, STATUS_PIN_BY_N = 0x200, STATUS_INT_CP = 0x100;
    u32 status{};
    // +0x0C: a command's flash byte address (a page's, in logical bytes: page n at n * 0x200), and
    // for the page buffer's moves the buffer's offset, which each move advances by 4 (libxenon sets
    // it to 0, then moves 4 bytes a command; the kernel sets 0x200 to read the spare bytes).
    u32 address{};
    // +0x10: the word the last move took from the page buffer, or the next to put in it.
    u32 data{};
    // +0x1C, +0x20: where a DMA puts the pages' data and their spare bytes in RAM (physical).
    u32 data_dma{}, spare_dma{};
    std::array<u8, PHYSICAL_PAGE> buffer{};
    // +0x14, +0x18: after a logical read, the logical address read and the physical address the
    // controller found it at, both byte addresses in 0x200-byte pages. The 4532 kernel's driver
    // copies both into the request after a logical operation (its DPC, 0x800872FC); the config
    // reader at 0x800627A4 takes PHYSICAL >> 9 as a page, rounds it down to its block and erases
    // that block, so PHYSICAL is the page's physical address in that form. No block is remapped
    // here, so the two are equal. For a DMA of several pages, the first page's (inferred: the
    // kernel's only multi-page logical DMA has not been seen yet); after a read across a block
    // boundary their value has no source and reading them stops. Unset (and reading them stops)
    // until a logical read. A physical read (to the buffer or by DMA) sets PHYSICAL to its address
    // and leaves LOGICAL (inferred): the 17559 kernel reads both after a physical DMA (0x80095D88),
    // keeps PHYSICAL and discards LOGICAL, which reads 0 (reported) before any logical read.
    u32 logical{}, physical{};
    bool translated{}, translated_across_blocks{}, physical_read{};

    // The flash: its pages with their spare bytes (empty where the image had none), and RAM for DMA.
    // Writes and erases change it for the run; the image file is not written back.
    std::vector<u8> *flash{};
    // The same flash as the read window (BAR1) shows it, data bytes only: kept in step with writes.
    std::vector<u8> *window{};
    // The last two commands, for the unlock sequences: 0x55 then 0xAA before a page write, 0xAA then
    // 0x55 before a block erase (libxenon's sfcx_write_page and sfcx_erase_block).
    u32 previous[2]{};
    u8 *ram{};
    u64 ram_size{};
    // Before it reads or writes RAM from `physical` (`bytes`): the machine puts bytes the GPU holds
    // newer there into RAM first (resolves kept on the GPU, core::settle_kept). Unset: nothing.
    void (*settle_ram)(void *context, u32 physical, u32 bytes){};
    void *settle_context{};
    void settle(u64 physical, u64 bytes) const {
        if (settle_ram) settle_ram(settle_context, static_cast<u32>(physical), static_cast<u32>(bytes));
    }
    // Set where a command's completion raised the controller's interrupt; the machine routes it
    // (the PCI bridge's slot 13) and clears this.
    bool irq_raise{};

    // Power-on, for a flash of flash_bytes logical bytes.
    void reset(size_t flash_bytes);
    // A 32-bit register's own (little-endian) value at `offset` into BAR0. False with `why` set
    // where the machine stops.
    bool read(u32 offset, u32 &value, char *why, size_t why_size);
    bool write(u32 offset, u32 value, char *why, size_t why_size);

private:
    bool command(u32 cmd, char *why, size_t why_size);
    // Page `page`'s physical bytes, for a read the controller makes: false with `why` set where
    // the page is beyond the flash or the case is not modelled.
    const u8 *page_for_read(u32 page, bool logical, char *why, size_t why_size);
    void complete();
};

} // namespace SFCX
} // namespace XBOX360
