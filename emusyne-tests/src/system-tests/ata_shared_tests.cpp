// The shared ATA parts a SATA or IDE controller is built from: the SFF-8038i bus master and the
// Serial ATA link registers; the packet device's Xbox 360 drive model.
#include <cstdio>
#include <cstring>
#include <vector>

#include "component/misc/ata/bus_master.h"
#include "component/misc/ata/sata_link.h"
#include "component/scsi/scsi_device.h"

namespace {

int failures = 0;

void check(bool ok, const char *what) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

std::vector<u8> ram(0x30000);

bool ram_read(void *, u64 address, u8 *out, u32 bytes) {
    if (address + bytes > ram.size()) return false;
    std::memcpy(out, ram.data() + address, bytes);
    return true;
}

bool ram_write(void *, u64 address, const u8 *in, u32 bytes) {
    if (address + bytes > ram.size()) return false;
    std::memcpy(ram.data() + address, in, bytes);
    return true;
}

void put_prd(u32 at, u32 address, u32 descriptor) {
    for (u32 i = 0; i < 4; ++i) {
        ram[at + i] = static_cast<u8>(address >> (8 * i));
        ram[at + 4 + i] = static_cast<u8>(descriptor >> (8 * i));
    }
}

// A drive with `bytes` staged for the host, as a READ DMA leaves it.
void stage(ATA::core &drive, u32 bytes) {
    drive.reset();
    drive.dma_pending = drive.dma_to_host = true;
    drive.dma_data.resize(bytes);
    for (u32 i = 0; i < bytes; ++i) drive.dma_data[i] = static_cast<u8>(i * 7 + 1);
    drive.dma_position = 0;
}

void start(ATA::bus_master &bm, u32 table, bool to_memory) {
    bm.reset();
    for (u32 i = 0; i < 4; ++i) bm.write8(4 + i, static_cast<u8>(table >> (8 * i)));
    bm.write8(0, static_cast<u8>((to_memory ? 8 : 0) | 1));
}

} // namespace

int main() {
    const ATA::bus_master::memory mem{nullptr, ram_read, ram_write};
    ATA::core drive{};
    ATA::bus_master bm{};

    // Registers: start sets active, the table is dword-aligned, error and interrupt clear by writing 1.
    start(bm, 0x103, true);
    check(bm.status & 1, "start sets active");
    check(bm.table == 0x100, "the table pointer is dword-aligned");
    bm.status |= 6;
    bm.write8(2, 4);
    check((bm.status & 6) == 2, "writing 1 clears the interrupt bit only");
    bm.write8(0, 8);
    check(!(bm.status & 1), "stop clears active");

    // Two regions, the second marked last: the data lands in both, the engine stops, the drive is done.
    stage(drive, 1024);
    put_prd(0x100, 0x1000, 512);
    put_prd(0x108, 0x2000, 0x80000000u | 512);
    start(bm, 0x100, true);
    check(bm.transfer(drive, mem) == ATA::bus_master::outcome::moved, "a two-region table moves");
    bool same = true;
    for (u32 i = 0; i < 512; ++i)
        same &= ram[0x1000 + i] == static_cast<u8>(i * 7 + 1) && ram[0x2000 + i] == static_cast<u8>((i + 512) * 7 + 1);
    check(same, "the data is in both regions, in order");
    check(!(bm.status & 1) && !(bm.status & 2), "the last region stops the engine, without error");
    check(!drive.dma_pending, "the drive's DMA is finished");

    // A count of 0 is 64 KB.
    stage(drive, 0x10000);
    put_prd(0x100, 0x10000, 0x80000000u);
    start(bm, 0x100, true);
    check(bm.transfer(drive, mem) == ATA::bus_master::outcome::moved && !drive.dma_pending, "a count of 0 moves 64 KB");

    // Refusals: a region across a 64 KB boundary; the direction disagreeing with the drive's.
    stage(drive, 512);
    put_prd(0x100, 0xff00, 0x80000000u | 512);
    start(bm, 0x100, true);
    check(bm.transfer(drive, mem) == ATA::bus_master::outcome::error && (bm.status & 2) && !(bm.status & 1),
          "a region across 64 KB is an error");
    stage(drive, 512);
    put_prd(0x100, 0x1000, 0x80000000u | 512);
    start(bm, 0x100, false);
    check(bm.transfer(drive, mem) == ATA::bus_master::outcome::error, "the wrong direction is an error");

    // Stopped, or nothing staged: idle.
    bm.reset();
    check(bm.transfer(drive, mem) == ATA::bus_master::outcome::idle, "a stopped engine is idle");

    // The interrupt bit follows the drive line's rising edge.
    bm.reset();
    bm.note_irq(true);
    check(bm.status & 4, "a rising interrupt line sets the bit");
    bm.write8(2, 4);
    bm.note_irq(true);
    check(!(bm.status & 4), "a line held high does not set it again");

    // The SATA link registers.
    ATA::sata_link link{};
    link.device_attached = true;
    check(link.read(0) == 0x113, "a device on an idle link: DET 3, Gen1, active");
    link.write(2, 1);
    check(link.read(0) == 1, "COMRESET held: DET 1");
    link.write(2, 4);
    check(link.read(0) == 4, "offline: DET 4");
    link.write(2, 0);
    link.device_attached = false;
    check(link.read(0) == 0, "no device: DET 0");
    link.serror = 0x04010000;
    link.write(1, 0x00010000);
    check(link.read(1) == 0x04000000, "SError clears where 1 is written");
    link.write(0, 0xffff);
    check(link.read(0) == 0, "SStatus is read-only");

    // The Xbox 360 drive's READ DVD STRUCTURE, format 0 (physical format): a dual-layer pressed disc
    // through opposite track paths; another drive model refuses the command.
    {
        static std::vector<u8> disc(2048 * 1000, 0);
        SCSI::device dvd{};
        dvd.attach_mapped(disc.data(), disc.size(), true);
        dvd.block_size = 2048;
        const u8 cdb[12]{0xad, 0, 0, 0, 0, 0, 0, 0, 0, 24, 0, 0};
        std::vector<u8> in;
        check(dvd.command(cdb, 12, in, {}) != 0, "a generic drive refuses READ DVD STRUCTURE");
        dvd.ident = SCSI::personality::xbox360;
        check(dvd.command(cdb, 12, in, {}) == 0 && in.size() == 24, "the 360's drive answers it, cut to the 24 bytes asked for");
        check(in[0] == 0x08 && in[1] == 0x02, "2050 bytes follow the length");
        check(in[6] == 0x31 && (in[6] & 0x0f) == 1, "two layers, opposite track path, embossed");
        check(in[9] == 0x03 && in[10] == 0 && in[11] == 0, "the data area starts at PSN 30000h");
        check(in[17] == 0x03 && in[18] == 0x01 && in[19] == 0xf3, "layer 0 ends after half the sectors (500)");
        const u8 other[12]{0xad, 0, 0, 0, 0, 0, 0, 0x04, 0, 24, 0, 0};
        check(dvd.command(other, 12, in, {}) != 0 && dvd.sense_asc == 0x24, "another format: INVALID FIELD IN CDB");
    }

    std::printf("ata-shared-tests: %s (%d failed)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
