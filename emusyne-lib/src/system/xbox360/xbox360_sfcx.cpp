#include <cstdio>
#include "helpers/ram_write_log.h"
#include <cstring>

#include "helpers/report_unmodelled.h"
#include "xbox360_sfcx.h"

namespace XBOX360::SFCX {

namespace {
// libxenon's command numbers (xenon_sfcx.h).
enum : u32 {
    PAGE_BUF_TO_REG = 0x00,
    REG_TO_PAGE_BUF = 0x01,
    LOG_PAGE_TO_BUF = 0x02,
    PHY_PAGE_TO_BUF = 0x03,
    WRITE_PAGE_TO_PHY = 0x04,
    BLOCK_ERASE = 0x05,
    DMA_LOG_TO_RAM = 0x06,
    DMA_PHY_TO_RAM = 0x07,
    DMA_RAM_TO_PHY = 0x08,
    UNLOCK_CMD_0 = 0x55,
    UNLOCK_CMD_1 = 0xaa,
};

bool erased(const u8 *page) {
    for (u32 i = 0; i < PHYSICAL_PAGE; ++i)
        if (page[i] != 0xff) return false;
    return true;
}
} // namespace

void core::reset(size_t flash_bytes) {
    // The size field is the flash's (the image's size); the controller type is the original one, a
    // Xenon board's. No source gives the other bits' power-on values (the timing delays, the debug
    // fields): 0, reported when read.
    size_field = flash_bytes == (16u << 20) ? 1 : flash_bytes == (32u << 20) ? 2 : flash_bytes == (64u << 20) ? 3 : 0;
    config = size_field << 4;
    status = 0;
    address = data = data_dma = spare_dma = 0;
    buffer.fill(0);
    logical = physical = 0;
    physical_read = false;
    translated = translated_across_blocks = false;
    irq_raise = false;
    previous[0] = previous[1] = 0;
}

void core::complete() {
    // A flash operation done: its interrupt where enabled. The page buffer's moves to and from the
    // data register are register work, not flash operations, and raise none (inferred: the kernel's
    // DPC makes 132 of them a page with the interrupt enabled and never waits on one).
    if (config & CONFIG_INT_EN) {
        status |= STATUS_INT_CP;
        irq_raise = true;
    }
}

const u8 *core::page_for_read(u32 page, bool logical, char *why, size_t why_size) {
    if (!flash || flash->empty()) {
        std::snprintf(why, why_size, "flash controller: the flash image has no spare bytes, which the controller reads");
        return nullptr;
    }
    if (static_cast<u64>(page + 1) * PHYSICAL_PAGE > flash->size()) {
        std::snprintf(why, why_size, "flash controller: page %x is beyond the flash (an error status not modelled)", page);
        return nullptr;
    }
    const u8 *p = flash->data() + static_cast<size_t>(page) * PHYSICAL_PAGE;
    const u32 block = page / (BLOCK / PAGE);
    if (logical) {
        // A logical read finds the block whose spare bytes carry that logical number (libxenon's
        // layout 0: bytes 0-1); with no remapped block, the block of that number itself. Where the
        // block is erased or carries another number, what the controller does (search the
        // replacement blocks; raise "replacement not found" or "illegal logical") has no source.
        if (erased(p)) {
            std::snprintf(why, why_size, "flash controller: a logical read of erased block %x: its status has no source", block);
            return nullptr;
        }
        const u32 number = p[PAGE] | (u32(p[PAGE + 1]) << 8);
        if (number != block) {
            std::snprintf(why, why_size, "flash controller: a logical read of block %x, which carries logical number %x: "
                                         "remapped blocks are not modelled", block, number);
            return nullptr;
        }
        report_unmodelled("xbox360 flash controller", "logical read: each block its own (no remapped blocks)");
    }
    if (!(config & CONFIG_ECC_DIS) && !erased(p) && !page_ecc_ok(p)) {
        std::snprintf(why, why_size, "flash controller: page %x fails its ECC: correction and the ECC status are not modelled", page);
        return nullptr;
    }
    if (erased(p)) report_unmodelled("xbox360 flash controller", "an erased page read: no ECC error (inferred)");
    return p;
}

bool core::command(u32 cmd, char *why, size_t why_size) {
    switch (cmd) {
        case PAGE_BUF_TO_REG:
        case REG_TO_PAGE_BUF: {
            if (address & 3 || address + 4 > PHYSICAL_PAGE) {
                std::snprintf(why, why_size, "flash controller: page buffer move at offset %x: not modelled", address);
                return false;
            }
            u8 *at = buffer.data() + address;
            if (cmd == PAGE_BUF_TO_REG) data = at[0] | (u32(at[1]) << 8) | (u32(at[2]) << 16) | (u32(at[3]) << 24);
            else at[0] = u8(data), at[1] = u8(data >> 8), at[2] = u8(data >> 16), at[3] = u8(data >> 24);
            address += 4;
            return true;
        }
        case LOG_PAGE_TO_BUF:
        case PHY_PAGE_TO_BUF: {
            if (address % PAGE) {
                std::snprintf(why, why_size, "flash controller: a page read at %x, not a page's start: not modelled", address);
                return false;
            }
            const u8 *p = page_for_read(address / PAGE, cmd == LOG_PAGE_TO_BUF, why, why_size);
            if (!p) return false;
            std::memcpy(buffer.data(), p, PHYSICAL_PAGE);
            if (cmd == LOG_PAGE_TO_BUF) {
                logical = physical = address;
                translated = true;
                translated_across_blocks = false;
            } else {
                physical = address;
                physical_read = true;
                translated_across_blocks = false;
            }
            complete();
            return true;
        }
        case DMA_LOG_TO_RAM:
        case DMA_PHY_TO_RAM: {
            const u32 pages = ((config >> 6) & 0xf) + 1;
            if (address % PAGE) {
                std::snprintf(why, why_size, "flash controller: a DMA from %x, not a page's start: not modelled", address);
                return false;
            }
            const bool spare = cmd == DMA_PHY_TO_RAM;
            if (!ram || data_dma + u64{pages} * PAGE > ram_size || (spare && spare_dma + u64{pages} * SPARE > ram_size)) {
                std::snprintf(why, why_size, "flash controller: a DMA of %u pages to %08x (spare bytes %08x): outside RAM",
                              pages, data_dma, spare_dma);
                return false;
            }
            for (u32 n = 0; n < pages; ++n) {
                const u8 *p = page_for_read(address / PAGE + n, !spare, why, why_size);
                if (!p) return false;
                settle(data_dma + n * PAGE, PAGE);
                std::memcpy(ram + data_dma + n * PAGE, p, PAGE);
                jsm::g_ram_write_log.note(ram + data_dma + n * PAGE, PAGE);
                // A logical DMA's spare bytes go nowhere: the kernel leaves +0x20 at 0 for one
                // (0x80087608), and RAM at 0 is the hypervisor's (inferred).
                if (spare) {
                    settle(spare_dma + n * SPARE, SPARE);
                    std::memcpy(ram + spare_dma + n * SPARE, p + PAGE, SPARE);
                    jsm::g_ram_write_log.note(ram + spare_dma + n * SPARE, SPARE);
                }
            }
            if (!spare) {
                logical = physical = address;
                translated = true;
                translated_across_blocks = address / BLOCK != (address + (pages - 1) * PAGE) / BLOCK;
                if (pages > 1) report_unmodelled("xbox360 flash controller", "a logical DMA of several pages: the logical and physical "
                                                                             "registers name the first page (inferred)");
            } else {
                physical = address;
                physical_read = true;
                translated_across_blocks = false;
                if (pages > 1) report_unmodelled("xbox360 flash controller", "a physical DMA of several pages: the physical register "
                                                                             "names the first page (inferred)");
            }
            // The page buffer and the address after a DMA have no source; left as they were.
            report_unmodelled("xbox360 flash controller", "DMA from the flash: the page buffer and the address after it are not modelled");
            complete();
            return true;
        }
        case UNLOCK_CMD_0:
        case UNLOCK_CMD_1:
            return true; // kept in `previous` by write()
        case WRITE_PAGE_TO_PHY:
        case DMA_RAM_TO_PHY:
        case BLOCK_ERASE: {
            const bool erase = cmd == BLOCK_ERASE, dma = cmd == DMA_RAM_TO_PHY;
            // libxenon unlocks 55h AAh before a page write and AAh 55h before an erase; a DMA write is
            // taken to want the page write's (inferred).
            const u32 first = erase ? UNLOCK_CMD_1 : UNLOCK_CMD_0, second = erase ? UNLOCK_CMD_0 : UNLOCK_CMD_1;
            if (previous[0] != first || previous[1] != second) {
                std::snprintf(why, why_size, "flash controller: a %s without its unlock sequence (%02xh %02xh before it): "
                                             "what the controller does has no source",
                              erase ? "block erase" : dma ? "DMA write" : "page write", previous[0], previous[1]);
                return false;
            }
            if (!(config & CONFIG_WP_EN)) {
                std::snprintf(why, why_size, "flash controller: a %s with writes not enabled (configuration bit 3): "
                                             "its error status has no source", erase ? "block erase" : "page write");
                return false;
            }
            if (!flash || flash->empty()) {
                std::snprintf(why, why_size, "flash controller: the flash image has no spare bytes, which a write needs");
                return false;
            }
            const u32 page = address / PAGE, pages = erase ? BLOCK / PAGE : dma ? ((config >> 6) & 0xf) + 1 : 1;
            if (dma && (!ram || data_dma + u64{pages} * PAGE > ram_size || spare_dma + u64{pages} * SPARE > ram_size)) {
                std::snprintf(why, why_size, "flash controller: a DMA of %u pages from %08x (spare bytes %08x): outside RAM",
                              pages, data_dma, spare_dma);
                return false;
            }
            const u32 start = erase ? page / pages * pages : page;
            if (address % PAGE || static_cast<u64>(start + pages) * PHYSICAL_PAGE > flash->size()) {
                std::snprintf(why, why_size, "flash controller: a %s at %x: not a page's start, or beyond the flash",
                              erase ? "block erase" : "page write", address);
                return false;
            }
            u8 *p = flash->data() + static_cast<size_t>(start) * PHYSICAL_PAGE;
            if (erase) {
                std::memset(p, 0xff, static_cast<size_t>(pages) * PHYSICAL_PAGE);
            } else if (dma) {
                // Each page's data from the data buffer and its spare bytes from the spare buffer (the
                // Xenon emulator's reading, documentation only); NAND programming only clears bits.
                for (u32 n = 0; n < pages; ++n) {
                    u8 *q = p + static_cast<size_t>(n) * PHYSICAL_PAGE;
                    for (u32 i = 0; i < PAGE; ++i) q[i] &= ram[data_dma + n * PAGE + i];
                    for (u32 i = 0; i < SPARE; ++i) q[PAGE + i] &= ram[spare_dma + n * SPARE + i];
                }
            } else {
                // NAND programming only clears bits: the page ends as its old bytes AND the new.
                for (u32 i = 0; i < PHYSICAL_PAGE; ++i) p[i] &= buffer[i];
            }
            if (window && static_cast<u64>(start + pages) * PAGE <= window->size())
                for (u32 n = 0; n < pages; ++n)
                    std::memcpy(window->data() + static_cast<size_t>(start + n) * PAGE, p + static_cast<size_t>(n) * PHYSICAL_PAGE, PAGE);
            report_unmodelled("xbox360 flash controller", erase ? "a block erased: for this run only, the image file is not written"
                                                          : dma ? "pages written by DMA: for this run only, the image file is not written"
                                                                : "a page written: for this run only, the image file is not written");
            complete();
            return true;
        }
        default:
            std::snprintf(why, why_size, "flash controller command %02xh (%s): not modelled", cmd,
                          cmd == WRITE_PAGE_TO_PHY ? "write a page" : cmd == BLOCK_ERASE ? "erase a block"
                          : cmd == DMA_RAM_TO_PHY  ? "DMA to the flash"
                          : cmd == UNLOCK_CMD_0 || cmd == UNLOCK_CMD_1 ? "an unlock" : "unknown");
            return false;
    }
}

bool core::read(u32 offset, u32 &value, char *why, size_t why_size) {
    switch (offset) {
        case 0x00:
            if (!size_field) {
                std::snprintf(why, why_size, "flash controller configuration: the flash image is no size the "
                                             "original controller knows (16, 32 or 64 MB)");
                return false;
            }
            report_unmodelled("xbox360 flash controller",
                              "configuration read: the size field from the image, the original controller; "
                              "the other bits' power-on values have no source (0 until written)",
                              config);
            value = config;
            return true;
        case 0x04:
            report_unmodelled("xbox360 flash controller", "status read: commands complete at once (not busy, R/B# 1, WP# 0)");
            value = (status & STATUS_LATCHED) | STATUS_PIN_BY_N;
            return true;
        case 0x10:
            value = data;
            return true;
        case 0x1c:
        case 0x20:
            // CB_B 1942 writes 0 to both and reads them back (its list at 0x6898, at 0x4274).
            report_unmodelled("xbox360 flash controller", "DMA address registers (+0x1C data, +0x20 spare) read: as "
                                                          "written (inferred; no source gives a read of them)",
                              offset);
            value = offset == 0x1c ? data_dma : spare_dma;
            return true;
        case 0x14:
            if (!translated) {
                report_unmodelled("xbox360 flash controller", "logical address register read before any logical read: 0 (no source; "
                                                              "the 17559 kernel discards it, 0x80095D98)");
                value = 0;
                return true;
            }
            [[fallthrough]];
        case 0x18:
            if (offset == 0x18 && physical_read && !translated_across_blocks) {
                report_unmodelled("xbox360 flash controller", "physical address register: the last read's page, a physical read's own (inferred)");
                value = physical;
                return true;
            }
            if (!translated || translated_across_blocks) {
                std::snprintf(why, why_size, "flash controller +0x%x (the %s address register): %s", offset,
                              offset == 0x14 ? "logical" : "physical",
                              translated ? "after a logical DMA across a block boundary, its value has no source"
                                         : "read before any logical read: its value has no source");
                return false;
            }
            report_unmodelled("xbox360 flash controller", offset == 0x14 ? "logical address register: the last logical read's address (inferred from its name)"
                                                                        : "physical address register: the last logical read's page, unremapped");
            value = offset == 0x14 ? logical : physical;
            return true;
        default:
            std::snprintf(why, why_size, "flash controller +0x%x: not modelled", offset);
            return false;
    }
}

bool core::write(u32 offset, u32 value, char *why, size_t why_size) {
    switch (offset) {
        case 0x00: {
            if (value & CONFIG_SW_RST) {
                std::snprintf(why, why_size, "flash controller configuration %08x: a software reset is not modelled", value);
                return false;
            }
            if ((value & CONFIG_FLASH_SIZE) != (config & CONFIG_FLASH_SIZE)) {
                std::snprintf(why, why_size, "flash controller configuration %08x: changes the flash's size field "
                                             "(%u), which the flash fixes", value, size_field);
                return false;
            }
            report_unmodelled("xbox360 flash controller", "configuration written: kept (interrupt enable, write enable, "
                                                          "ECC and DMA length take effect when a command runs)", value);
            config = value;
            return true;
        }
        case 0x04:
            if (value & status & STATUS_LATCHED)
                report_unmodelled("xbox360 flash controller", "status written: clears the latched bits it sets (inferred)", value & status & STATUS_LATCHED);
            status &= ~(value & STATUS_LATCHED);
            return true;
        case 0x08: {
            if (!command(value, why, why_size)) return false;
            previous[0] = previous[1];
            previous[1] = value;
            return true;
        }
        case 0x0c:
            address = value;
            return true;
        case 0x10:
            data = value;
            return true;
        case 0x1c:
            data_dma = value;
            return true;
        case 0x20:
            spare_dma = value;
            return true;
        default:
            std::snprintf(why, why_size, "flash controller +0x%x: not modelled (writing %08x)", offset, value);
            return false;
    }
}

} // namespace XBOX360::SFCX
