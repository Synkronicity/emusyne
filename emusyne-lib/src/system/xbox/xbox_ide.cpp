#include "xbox_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

namespace XBOX {
bool core::ide_dma_decodes(u16 port, u8 width) const {
    const u32 base = ide_pci.dma_bar & ~15u;
    return (ide_pci.command & 1) && base && base <= 0xfff0 && (width == 1 || width == 2 || width == 4) &&
        port >= base && static_cast<u32>(port) + width <= base + 16;
}

void core::update_ide_irq() {
    const bool level = ata.irq() && (!ide_done_at || now() >= ide_done_at);
    if (level && !ata.sampled_irq) ata.bus_masters[0].status |= 4;
    ata.sampled_irq = level;
    lpc.set_device_irq(irq_source::ide, level);
}

bool core::ide_dma_read(u16 port, u8 width, u32 &value) {
    value = 0;
    for (u8 n = 0; n < width; ++n) {
        const u8 offset = (port + n) & 15, reg = offset & 7;
        const auto &master = ata.bus_masters[offset >> 3];
        const u8 byte = reg == 0 ? master.command : reg == 2 ? master.status : reg >= 4                                       ? static_cast<u8>(master.table >> (8 * (reg - 4))) : 0;
        value |= static_cast<u32>(byte) << (n * 8);
    }
    return true;
}

bool core::ide_dma_write(u16 port, u8 width, u32 value) {
    for (u8 n = 0; n < width; ++n) {
        const u8 offset = (port + n) & 15, reg = offset & 7, byte = value >> (n * 8);
        if ((reg == 1 || reg == 3) && byte) return false;
        if (offset == 8 && (byte & 1)) return false; // secondary cable is not wired
        const auto &master = ata.bus_masters[offset >> 3];
        if (reg == 0 && (master.status & 1) && (byte & 1) && ((byte ^ master.command) & 8)) return false;
    }
    for (u8 n = 0; n < width; ++n) {
        const u8 offset = (port + n) & 15, reg = offset & 7, byte = value >> (n * 8);
        auto &master = ata.bus_masters[offset >> 3];
        if (reg == 0) {
            const bool start = (byte & 1) && !(master.command & 1);
            master.command = byte & 9;
            if (!(byte & 1)) master.status &= ~1u;
            else if (start) master.status |= 1;
        } else if (reg == 2) master.status = (master.status & ~static_cast<u8>(byte & 6) & ~0x60u) | (byte & 0x60);
        else if (reg >= 4) {
            const u32 shift = 8 * (reg - 4);
            master.table = ((master.table & ~(255u << shift)) | (static_cast<u32>(byte) << shift)) & ~3u;
        }
    }
    ide_transfer();
    return true;
}

void core::ide_transfer() {
    auto &master = ata.bus_masters[0];
    auto &drive = ata.drives[ata.selected];
    if (!(master.status & 1) || !(master.command & 1) || !drive.dma_pending) return;
    if (!(ide_pci.command & 4) || !(ide_pci.channels & 2)) return;
    const auto bus_error = [&] {
        master.status = (master.status & ~1u) | 2;
        ide_pci.dma_fault_status |= 0x2000;
    };
    if (static_cast<bool>(master.command & 8) != drive.dma_to_host) {
        bus_error();
        return;
    }
    const auto ram_span = [&](u32 address, u32 count, u32 &physical) {
        if (!count || static_cast<u64>(address) + count > 0x100000000ull) return false;
        physical = ram_backing_address(address);
        if (physical >= ram_size || count > ram_size - physical) return false;
        return ram_backing_address(address + count - 1) == physical + count - 1;
    };
    const size_t started = drive.dma_position;
    struct segment { u32 physical, count; };
    std::vector<segment> parts;
    size_t remaining = drive.dma_data.size() - drive.dma_position;
    u32 table = master.table;
    bool end = false;
    while (remaining) {
        u32 physical;
        if ((table & 0xffff) > 0xfff8 || !ram_span(table, 8, physical)) {
            bus_error();
            return;
        }
        settle_pending_ram(physical, 8, false);
        const auto *p = ram_data() + physical;
        const auto le32 = [&](u32 off) { return static_cast<u32>(p[off]) | (static_cast<u32>(p[off + 1]) << 8) | (static_cast<u32>(p[off + 2]) << 16) | (static_cast<u32>(p[off + 3]) << 24); };
        const u32 address = le32(0), descriptor = le32(4), length = (descriptor & 0xfffe) ? descriptor & 0xfffe : 65536;
        const u32 count = std::min<size_t>(length, remaining);
        if ((address & 1) || (descriptor & 0x7fff0001) || (address & 0xffff) + length > 65536 ||
            !ram_span(address, count, physical)) {
            bus_error();
            return;
        }
        parts.push_back({physical, count});
        remaining -= count;
        end = (descriptor >> 31) && count == length;
        if (end || !remaining) break;
        if ((table & 0xffff) >= 0xfff8) {
            bus_error();
            return;
        }
        table += 8;
    }
    for (const auto &part : parts) {
        u32 done = 0;
        while (done < part.count) {
            const u32 address = part.physical + done, count = std::min(part.count - done, 4096 - (address & 4095));
            auto *data = drive.dma_data.data() + drive.dma_position;
            if (drive.dma_to_host) device_write(address, data, count);
            else device_read(address, data, count);
            drive.dma_position += count;
            done += count;
        }
    }
    if (!drive.dev1()) {
        const size_t sectors = drive.dma_position / 512;
        drive.sec_count = static_cast<u8>(drive.xfer_left - sectors);
    }
    if (end) master.status &= ~1u;
    // Short EOT leaves the device requesting the rest, with no IRQ.
    // Oversized PRDs leave Active set until software stops the controller.
    const size_t moved = drive.dma_position - started;
    const u64 service = moved && drive_timing_mode != drive_timing::instant ? ide_service_ticks(drive, started, moved) : 0;
    drive.finish_dma();
    if (service) {
        ide_done_at = now() + service;
        ide_done_cpu = dynamic.enabled ? cpu_time_now() + service : 0;
        schedule_deadline(ide_done_at);
    }
    update_ide_irq();
}

// An interrupt held until ide_done_at is let go no sooner.
void core::watch_late_disk() {
    late_disk = true;
    if (ide_done_at) return;
    ide_done_at = now() + late_disk_ticks;
    ide_done_cpu = 0;
    schedule_deadline(ide_done_at);
}

void core::poll_late_disk() {
    late_disk = false;
    bool waiting = false, over = false;
    for (auto &drive : ata.drives) {
        if (drive.late == ATA::core::late_kinds::none) continue;
        if (drive.take_late()) over = true;
        else waiting = true;
    }
    if (waiting) watch_late_disk();
    if (!over) return;
    ide_transfer();
    update_ide_irq();
}

// Leaving the dynamic clock: what the host has under way ends now, not at a time the host sets.
void core::settle_late_disk() {
    if (!late_disk) return;
    late_disk = false;
    for (auto &drive : ata.drives)
        while (drive.late != ATA::core::late_kinds::none && !drive.take_late())
            std::this_thread::sleep_for(std::chrono::microseconds(100));
    ide_transfer();
    update_ide_irq();
}

u64 core::ide_service_ticks(const ATA::core &drive, size_t first, size_t bytes) {
    // No drive moves the data faster than the bus at its transfer mode.
    if (drive_timing_mode != drive_timing::realistic)
        return std::max(ide_done_ticks, ATA::disk_timing::sector_transfer_ns(drive.transfer_mode) * ((bytes + 511) / 512));
    const u64 start = now();
    if (!drive.dev1()) {
        // The hard disk
        const u64 sectors = (drive.resident ? drive.resident->size() : drive.image_size) / 512;
        if (sectors != hdd_timing.sectors()) hdd_timing.reset(sectors);
        const u32 total = static_cast<u32>(drive.dma_data.size() / 512);
        u64 at = start;
        for (u32 index = static_cast<u32>(first / 512), end = static_cast<u32>((first + bytes + 511) / 512); index < end && index < total; ++index)
            at += hdd_timing.phase_delay_ns(at, static_cast<u64>(drive.xfer_lba) + index, index, total, !drive.dma_to_host, drive.transfer_mode);
        return std::max<u64>(1, at - start);
    }
    // The DVD: a READ(10), READ(12) or READ CD packet names its first block, READ CD MSF its first frame; an audio
    // CD's sectors are 2352 bytes.
    const u8 *cdb = drive.cdb;
    const auto &disc = ata.optical;
    const u64 blocks = (disc.resident ? disc.resident->size() : disc.size_bytes) / 2048;
    if (blocks != dvd_timing.blocks()) dvd_timing.reset(blocks);
    u64 block = 0;
    if (cdb[0] == 0x28 || cdb[0] == 0xa8 || cdb[0] == 0xbe) block = (static_cast<u32>(cdb[2]) << 24) | (static_cast<u32>(cdb[3]) << 16) | (static_cast<u32>(cdb[4]) << 8) | cdb[5];
    if (cdb[0] == 0xb9) {
        const u64 frame = (cdb[3] * 60ull + cdb[4]) * 75ull + cdb[5];
        block = frame >= 150 ? frame - 150 : 0;
    }
    const u64 sector = disc.audio_tracks.empty() ? 2048 : 2352;
    return std::max<u64>(1, dvd_timing.read_ns(start, block + first / sector, (bytes + sector - 1) / sector));
}
}
