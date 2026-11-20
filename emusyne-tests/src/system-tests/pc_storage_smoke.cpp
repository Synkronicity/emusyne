#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>

#include "component/misc/ata/ata.h"
#include "helpers/simplebuf.h"

int main() {
    namespace fs = std::filesystem;
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path path = fs::temp_directory_path() /
        ("emusyne-pc-storage-" + std::to_string(nonce) + ".img");
    constexpr u64 image_offset = 65536;
    constexpr u64 image_size = 64ull * 1024 * 1024;
    constexpr u64 metadata_size = 4096;
    constexpr u32 test_lba = 100'000;
    {
        std::ofstream out(path, std::ios::binary);
        if (!out) return 1;
        out.seekp(static_cast<std::streamoff>(image_offset - 1));
        out.put('\x5A');
        out.seekp(static_cast<std::streamoff>(image_offset + image_size + metadata_size - 1));
        out.put('\x6B');
    }

    simplebuf8 mapping;
    std::string map_error;
    if (!mapping.map_file(path.string().c_str(), image_offset, image_size, true, true, map_error) ||
        mapping.sz != image_size)
        return 2;
    ATA::core drive;
    drive.image = mapping.ptr;
    drive.image_size = mapping.sz;
    drive.cyls = 131;
    drive.heads = 16;
    drive.spt = 63;
    for (u32 i = 0; i < sizeof drive.buf; ++i) drive.buf[i] = static_cast<u8>(i ^ 0xA5);
    drive.store_buf_to(test_lba);
    drive.build_identify();
    const auto *words = reinterpret_cast<const u16 *>(drive.buf);
    if ((static_cast<u32>(words[61]) << 16 | words[60]) != image_size / 512) return 3;

    // Timed WRITE reserves the whole command before first DRQ, then accepts
    // buffered PIO sectors without a BSY gap. The PC scheduler owns that one
    // readiness event; exercise its ATA completion contract here.
    constexpr u32 timed_lba = test_lba + 1;
    const auto address = [&](u32 lba, u8 count = 1) {
        drive.write_reg(6, static_cast<u8>(0xE0 | (lba >> 24)));
        drive.write_reg(3, static_cast<u8>(lba));
        drive.write_reg(4, static_cast<u8>(lba >> 8));
        drive.write_reg(5, static_cast<u8>(lba >> 16));
        drive.write_reg(2, count);
    };
    drive.rotating_timing = true;
    drive.reset();
    address(timed_lba, 2);
    drive.write_reg(7, 0x30);
    const u64 timed_offset = static_cast<u64>(timed_lba) * 512;
    const u64 next_offset = timed_offset + 512;
    if (drive.status != 0xD0 || !drive.pending_next || !drive.writing ||
        drive.data_ready() || drive.irq) return 7;
    drive.write_data16(0xDEAD); // data sent before DRQ must be rejected
    if (drive.buf_pos || mapping.ptr[timed_offset]) return 8;
    u64 reserved_ns = 0;
    for (u32 i = 0; i < 2; ++i)
        reserved_ns += drive.media_timing.phase_delay_ns(
            reserved_ns, timed_lba + i, i, 2, true, drive.transfer_mode);
    if (!reserved_ns || drive.media_timing.counters.write_commands != 1 ||
        drive.media_timing.counters.write_sectors != 2 ||
        drive.media_timing.counters.total_scheduled_ns != reserved_ns) return 9;
    drive.next_sector_ready();
    if (drive.pending_next || drive.status != 0x58 || drive.irq ||
        !drive.data_ready() || mapping.ptr[timed_offset]) return 10;
    for (u32 i = 0; i < 256; ++i)
        drive.write_data16(static_cast<u16>(0xB000u + i));
    if (drive.pending_next || !drive.writing || drive.status != 0x58 ||
        !drive.irq || drive.xfer_left != 1 ||
        mapping.ptr[timed_offset] != 0x00 ||
        mapping.ptr[timed_offset + 1] != 0xB0) return 11;
    drive.read_reg(7); // host acknowledges the intermediate IRQ
    for (u32 i = 0; i < 256; ++i)
        drive.write_data16(static_cast<u16>(0xC000u + i));
    if (drive.pending_next || drive.writing || drive.status != 0x50 ||
        !drive.irq || drive.xfer_left || mapping.ptr[next_offset] != 0x00 ||
        mapping.ptr[next_offset + 1] != 0xC0) return 12;
    address(timed_lba);
    drive.write_reg(7, 0x20);
    if (!drive.pending_next || !(drive.status & 0x80) || drive.data_ready())
        return 13;
    if (!drive.media_timing.phase_delay_ns(1'000'000, timed_lba, 0, 1, false, 0x08))
        return 14;
    drive.next_sector_ready();
    if (!drive.data_ready() || drive.read_data16() != 0xB000u) return 15;
    // SRST before first WRITE DRQ abandons the command without touching media.
    const u32 abandoned_lba = timed_lba + 2;
    const u64 abandoned_offset = static_cast<u64>(abandoned_lba) * 512;
    address(abandoned_lba);
    drive.write_reg(7, 0x30);
    drive.write_data16(0xC0DE);
    if (!drive.pending_next || drive.status != 0xD0 || drive.buf_pos ||
        mapping.ptr[abandoned_offset]) return 16;
    drive.write_devctl(4);
    drive.next_sector_ready();
    if (drive.pending_next || drive.status != 0x80 || drive.writing ||
        mapping.ptr[abandoned_offset]) return 17;
    drive.write_devctl(0);
    if (mapping.ptr[abandoned_offset] || drive.pending_next) return 18;
    mapping.release();

    std::ifstream in(path, std::ios::binary);
    in.seekg(static_cast<std::streamoff>(image_offset + static_cast<u64>(test_lba) * 512));
    u8 sector[512]{};
    in.read(reinterpret_cast<char *>(sector), sizeof sector);
    for (u32 i = 0; i < sizeof sector; ++i)
        if (sector[i] != static_cast<u8>(i ^ 0xA5)) return 4;
    in.seekg(static_cast<std::streamoff>(image_offset - 1));
    if (in.get() != '\x5A') return 5;
    in.seekg(static_cast<std::streamoff>(image_offset + image_size + metadata_size - 1));
    if (in.get() != '\x6B') return 6;
    in.close();
    fs::remove(path);

    std::printf("PC storage smoke: 64MB sliced mapping, high-sector ATA persistence\n");
    return 0;
}
