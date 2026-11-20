// PIIX3/PIIX4 bus-master IDE (82371SB/AB datasheets, "Bus Master IDE Registers"): the I/O range
// at the IDE function's BMIBA (BAR4) holds, per channel, a command register (+0: bit 0 start,
// bit 3 read-to-memory), a status register (+2: bit 0 active, bit 1 error and bit 2 interrupt
// write-1-to-clear, bits 5-6 the drive-DMA-capable flags software keeps there) and the physical
// address of a PRD table (+4, dword aligned); the secondary channel repeats them at +8. Each PRD
// is a physical base and a byte count (0 = 64K) not crossing a 64K boundary, bit 31 of its second
// dword marking the last.

bool core::ide_bm_decodes(u16 port) const {
    const u32 base = io.pci_ide_bar4 & 0xFFF0u;
    return (io.pci_ide_command & 1) && base && port >= base && port - base < 16;
}

u8 core::ide_bm_read8(u16 port) const {
    const u8 offset = port & 15, reg = offset & 7;
    const auto &bm = io.ide_bm[offset >> 3];
    if (reg == 0) return bm.command;
    if (reg == 2) return bm.status;
    if (reg >= 4) return static_cast<u8>(bm.table >> (8 * (reg - 4)));
    return 0;
}

void core::ide_bm_write8(u16 port, u8 val) {
    const u8 offset = port & 15, reg = offset & 7, channel = offset >> 3;
    auto &bm = io.ide_bm[channel];
    if (reg == 0) {
        const bool start = (val & 1) && !(bm.command & 1);
        bm.command = val & 9;
        if (!(val & 1)) {
            // Clearing start stops the engine; a transfer still under way is abandoned, and the
            // drive keeps its DMA request for the host to reset.
            bm.status &= ~1u;
            if (channel == 0) ide_dma_cancel();
        } else if (start) {
            bm.status |= 1;
            if (channel == 0) ide_dma_kick();
        }
    } else if (reg == 2) {
        bm.status = static_cast<u8>((bm.status & ~(val & 6) & ~0x60u) | (val & 0x60));
    } else if (reg >= 4) {
        const u32 shift = 8 * (reg - 4);
        bm.table = ((bm.table & ~(0xFFu << shift)) | (static_cast<u32>(val) << shift)) & ~3u;
    }
}

// A DMA transfer never runs at a PIO rate.
static u8 ide_dma_mode(u8 transfer_mode) {
    const u8 kind = transfer_mode & 0xF8;
    return kind == 0x20 || kind == 0x40 ? transfer_mode : 0x20;
}

void core::ide_dma_command() {
    io.ide_dma_ready = clock.now();
    if (!ata.dev1()) ++io.ide_dma_commands;
    if (ata.rotating_timing && !ata.dev1() && ata.present()) {
        const u64 hz = clock.timing_hz();
        const u64 now_ns = static_cast<u64>(
            static_cast<unsigned __int128>(clock.now()) * 1'000'000'000u / hz);
        const u32 sectors = static_cast<u32>(ata.dma_data.size() / 512);
        u64 wait_ns = 0;
        for (u32 i = 0; i < sectors; ++i)
            wait_ns += ata.media_timing.phase_delay_ns(now_ns + wait_ns,
                static_cast<u64>(ata.xfer_lba) + i, i, sectors, !ata.dma_to_host,
                ide_dma_mode(ata.transfer_mode));
        io.ide_dma_ready += static_cast<u64>(
            (static_cast<unsigned __int128>(wait_ns) * hz + 999'999'999u) / 1'000'000'000u);
    }
    ide_dma_kick();
}

void core::ide_dma_kick() {
    const auto &bm = io.ide_bm[0];
    if (ev_ide_dma_live || !(bm.status & 1) || !(bm.command & 1) || !ata.dma_pending) return;
    const u64 sectors = (ata.dma_data.size() - ata.dma_position + 511) / 512;
    const u64 ns = sectors * ATA::disk_timing::sector_transfer_ns(ide_dma_mode(ata.transfer_mode));
    const u64 bus_done = clock.now() + std::max<u64>(1, static_cast<u64>(
        (static_cast<unsigned __int128>(ns) * clock.timing_hz() + 999'999'999u) / 1'000'000'000u));
    ev_ide_dma_id = scheduler.only_add_abs(static_cast<i64>(std::max(bus_done, io.ide_dma_ready)), 0,
                                           this, &ev_ide_dma, &ev_ide_dma_live);
}

void core::ide_dma_cancel() {
    if (ev_ide_dma_id) scheduler.delete_if_exist(ev_ide_dma_id);
    ev_ide_dma_id = 0;
    ev_ide_dma_live = false;
}

void core::ev_ide_dma(void *ptr, u64, u64, u32) {
    auto *th = static_cast<core *>(ptr);
    th->ev_ide_dma_id = 0;
    th->ide_dma_transfer();
}

// A table or buffer outside RAM is a master abort: the error bit, the engine stopped, the drive
// left waiting.
void core::ide_dma_transfer() {
    auto &bm = io.ide_bm[0];
    if (!(bm.status & 1) || !(bm.command & 1) || !ata.dma_pending) return;
    const auto bus_error = [&] { bm.status = static_cast<u8>((bm.status & ~1u) | 2); };
    if (!(io.pci_ide_command & 4) || static_cast<bool>(bm.command & 8) != ata.dma_to_host) { bus_error(); return; }
    const auto in_ram = [&](u32 address, u32 count) {
        return count && static_cast<u64>(address) + count <= RAM_size &&
               !(address < 0x100000u && static_cast<u64>(address) + count > 0xA0000u);
    };
    struct segment { u32 address, count; };
    std::vector<segment> parts;
    size_t remaining = ata.dma_data.size() - ata.dma_position;
    u32 table = bm.table;
    bool end = false;
    while (remaining) {
        if (!in_ram(table, 8)) { bus_error(); return; }
        u32 address, descriptor;
        std::memcpy(&address, ram_at(table), 4);
        std::memcpy(&descriptor, ram_at(table + 4), 4);
        const u32 length = (descriptor & 0xFFFE) ? descriptor & 0xFFFE : 0x10000;
        const u32 count = static_cast<u32>(std::min<size_t>(length, remaining));
        if ((address & 1) || (address & 0xFFFF) + length > 0x10000 || !in_ram(address, count)) {
            bus_error();
            return;
        }
        parts.push_back({address, count});
        remaining -= count;
        end = (descriptor >> 31) && count == length;
        if (end || !remaining) break;
        if ((table & 0xFFFF) >= 0xFFF8) { bus_error(); return; }
        table += 8;
    }
    for (const auto &part : parts) {
        u32 done = 0;
        while (done < part.count) {
            const u32 address = part.address + done;
            const u32 count = std::min(part.count - done, 0x1000u - (address & 0xFFFu));
            u8 *data = ata.dma_data.data() + ata.dma_position;
            if (ata.dma_to_host) device_write(address, data, count);
            else std::memcpy(data, ram_at(address), count);
            ata.dma_position += count;
            done += count;
        }
    }
    // The last PRD reached: the engine goes idle. A table that described less than the drive
    // wants leaves the drive requesting the rest; one that described more stays active until
    // software stops it, both as on the part.
    if (end) bm.status &= ~1u;
    ata.finish_dma();
    if (!(ata.devctl & 2) && ata.consume_irq()) ata_irq();
}
