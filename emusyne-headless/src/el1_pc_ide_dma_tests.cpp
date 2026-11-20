// Bus-master IDE on the PC: the PIIX BMIBA registers, PRD walking into and out of RAM, the
// interrupt latch, and completion timed by the disk model (5400rpm, 7200rpm).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string_view>
#include <thread>

#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"

namespace {
int failures = 0;
void check(bool ok, const char *what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL pc-ide-dma: %s\n", what);
    ++failures;
}

constexpr u16 BM = 0xC000;         // BMIBA as POST would assign it
constexpr u32 PRD = 0x8000, BUF0 = 0x20000, BUF1 = 0x30000;
constexpr u32 LBA = 10;

void put32(PC::core &pc, u32 address, u32 value) { std::memcpy(pc.ram_at(address), &value, 4); }

void address(PC::core &pc, u32 lba, u8 count) {
    pc.io_write8(0x1F6, static_cast<u8>(0xE0 | (lba >> 24)));
    pc.io_write8(0x1F2, count);
    pc.io_write8(0x1F3, static_cast<u8>(lba));
    pc.io_write8(0x1F4, static_cast<u8>(lba >> 8));
    pc.io_write8(0x1F5, static_cast<u8>(lba >> 16));
}

// One two-sector DMA command; returns the board time its completion waits for the media.
u64 run_dma(PC::core &pc, u8 command, bool to_memory) {
    for (u32 n = 0; n < 4; ++n) pc.io_write8(BM + 4 + n, static_cast<u8>(PRD >> (8 * n)));
    pc.io_write8(BM + 2, 0x06); // clear interrupt and error
    address(pc, LBA, 2);
    const u64 issued = pc.clock.now();
    pc.io_write8(0x1F7, command);
    check(pc.ata.dma_pending, "the drive requests DMA");
    pc.io_write8(BM, to_memory ? 0x09 : 0x01);
    check((pc.io_read8(BM + 2) & 1) != 0, "start sets active");
    check(pc.ev_ide_dma_live, "completion scheduled");
    const u64 media = pc.io.ide_dma_ready - issued;
    pc.ide_dma_transfer(); // the event's work, now
    check(!pc.ata.dma_pending && pc.ata.status == 0x50, "the drive completes");
    const u8 status = pc.io_read8(BM + 2);
    check(!(status & 1), "the last PRD stops the engine");
    check((status & 4) != 0, "the drive's interrupt is latched");
    check(!(status & 2), "no bus error");
    pc.io_write8(BM, 0x00);
    return media;
}

void exercise(PC::core &pc, int model) {
    pc.io.pci_ide_command = 0x0005; // I/O space and bus master enabled
    pc.io.pci_ide_bar4 = BM | 1;
    put32(pc, PRD + 0, BUF0); put32(pc, PRD + 4, 512);
    put32(pc, PRD + 8, BUF1); put32(pc, PRD + 12, 0x80000000u | 512);
    for (u32 n = 0; n < 1024; ++n) pc.ata.image[LBA * 512 + n] = static_cast<u8>(n * 7 + model);
    // Multiword DMA 2, as the OS's driver selects it.
    pc.io_write8(0x1F6, 0xE0); pc.io_write8(0x1F1, 3); pc.io_write8(0x1F2, 0x22);
    pc.io_write8(0x1F7, 0xEF);
    check(pc.ata.transfer_mode == 0x22, "SET FEATURES selects MWDMA2");

    // The disk's reservation, as an independent model of the same drive computes it.
    ATA::disk_timing drive(pc.ata.image_size / 512, model == 2 ? ATA::disk_7200rpm : ATA::disk_5400rpm);
    const u64 hz = pc.clock.timing_hz();
    const u64 now_ns = static_cast<u64>(static_cast<unsigned __int128>(pc.clock.now()) * 1'000'000'000u / hz);
    u64 ns = 0;
    for (u32 i = 0; i < 2; ++i) ns += drive.phase_delay_ns(now_ns + ns, LBA + i, i, 2, false, 0x22);
    const u64 expected =
        static_cast<u64>((static_cast<unsigned __int128>(ns) * hz + 999'999'999u) / 1'000'000'000u);
    const u64 media = run_dma(pc, 0xC8, true); // READ DMA
    check(std::memcmp(pc.ram_at(BUF0), pc.ata.image + LBA * 512, 512) == 0 &&
          std::memcmp(pc.ram_at(BUF1), pc.ata.image + LBA * 512 + 512, 512) == 0,
          "READ DMA lands both sectors through the PRD table");
    if (media != expected) {
        std::fprintf(stderr, "FAIL pc-ide-dma: completion waits %llu ticks for the media, expected %llu\n",
                     static_cast<unsigned long long>(media), static_cast<unsigned long long>(expected));
        ++failures;
    }

    for (u32 n = 0; n < 512; ++n) {
        pc.ram_at(BUF0)[n] = static_cast<u8>(~n);
        pc.ram_at(BUF1)[n] = static_cast<u8>(n ^ 0x5A);
    }
    run_dma(pc, 0xCA, false); // WRITE DMA
    check(std::memcmp(pc.ata.image + LBA * 512, pc.ram_at(BUF0), 512) == 0 &&
          std::memcmp(pc.ata.image + LBA * 512 + 512, pc.ram_at(BUF1), 512) == 0,
          "WRITE DMA stores both sectors from RAM");

    // The engine's direction disagreeing with the command is a bus error: nothing moves.
    std::memset(pc.ram_at(BUF0), 0xEE, 512);
    for (u32 n = 0; n < 4; ++n) pc.io_write8(BM + 4 + n, static_cast<u8>(PRD >> (8 * n)));
    address(pc, LBA, 2);
    pc.io_write8(0x1F7, 0xC8);
    pc.io_write8(BM, 0x01); // start without read-to-memory
    pc.ide_dma_transfer();
    check((pc.io_read8(BM + 2) & 3) == 2, "a direction mismatch stops with an error");
    check(pc.ram_at(BUF0)[0] == 0xEE, "a failed transfer leaves RAM alone");
}

int run(int model) {
    system_config config{};
    config.pc_cpu = static_cast<i32>(PC::cpu_kind::pentium2);
    config.pc_bios = 1; config.pc_ram_mb = 16; config.pc_cpu_mhz = 300;
    config.pc_disk_model = model;
    auto pc = std::make_unique<PC::core>(config);
    pc->reset();
    if (!pc->host_mmu_enabled || !el1::install_pc_memory()) return 3;
    struct context { PC::core *pc; int model; } c{pc.get(), model};
    const int entered = el1::enter([](void *p) {
        auto &c = *static_cast<context *>(p);
        exercise(*c.pc, c.model);
        return 0;
    }, &c);
    const bool clean = el1::shutdown();
    el1::remove_pc_memory();
    return entered == 0 && clean ? 0 : 4;
}
} // namespace

int main(int argc, char **argv) {
    const std::string_view name = argc == 2 ? argv[1] : "";
    const int model = name == "5400rpm" ? 1 : name == "7200rpm" ? 2 : -1;
    if (model < 0) {
        std::fprintf(stderr, "usage: el1-pc-ide-dma-tests 5400rpm|7200rpm\n");
        return 2;
    }
    if (!el1::prepare_pc_memory()) return 3;
    int result = 1;
    std::thread worker([&] { result = run(model); });
    worker.join();
    if (result) return result;
    if (failures) return 1;
    std::printf("PC IDE DMA (%s): PRD reads/writes, interrupt latch, media-timed completion\n", argv[1]);
    return 0;
}
