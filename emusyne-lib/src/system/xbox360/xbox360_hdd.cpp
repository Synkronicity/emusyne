#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#include "helpers/sha1.h"
#include "xbox360_bus.h"

// The hard disk on the second SATA port: a raw image of the drive mapped into memory, the drive
// reporting it (the shared ATA core), and its link showing a device.
//
// Sources (documentation only): the retail drive's fixed layout and its security sector from the
// Free60 wiki (FATX, HDD) and aerosoul94's partition tables per kernel (1888's: Cache0 at sector
// 0x400, Cache1 0x400400, the dump partition 0x800400, the compatibility partition 0x907580 of
// 0x80000 sectors, Partition1 0x987580 to the end); the security sector's fields, confirmed on
// published dumps (wurthless-elektroniks/secsec360); the 360's FATX ("XTAF", big-endian) from the
// Free60 wiki and aerosoul94's write-up.
namespace XBOX360 {
namespace {
constexpr u64 SECURITY_SECTOR = 0x2000, COMPAT_START = 0x120EB0000ull, COMPAT_BYTES = 0x10000000ull,
              DATA_START = 0x130EB0000ull;
// The drive's own IDENTIFY strings, which its security sector repeats.
constexpr char SERIAL[] = "        EMUSYNE36001", FIRMWARE[] = "1.0     ",
               MODEL[] = "EMUSYNE 360 HARD DRIVE                  ";
// The logo area after the security sector: its size word and image, 3072 bytes from 0x2200, which
// the 1888 kernel hashes (SHA-1) and compares with the hash in the security sector (0x800773A0,
// through the drive request at 0x800DD738). A retail drive carries Microsoft's logo there; an
// emulated one leaves it empty and carries the hash of that.
constexpr u64 LOGO_AREA = 0x2200, LOGO_BYTES = 3072;

void put32(u8 *p, u32 v) { p[0] = u8(v >> 24), p[1] = u8(v >> 16), p[2] = u8(v >> 8), p[3] = u8(v); }

bool blank(const u8 *p, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (p[i]) return false;
    return true;
}

// An empty FATX volume: its header ("XTAF", a volume ID, 32 sectors a cluster, the root at
// cluster 1), the chain map (2-byte entries below 0xFFF0 clusters, else 4-byte) with entry 0 the
// media mark and the root's chain ended, and the root's cluster of 0xFF (no entries).
void format_fatx(u8 *volume, u64 bytes, u32 volume_id) {
    constexpr u32 SECTORS_PER_CLUSTER = 0x20, CLUSTER = SECTORS_PER_CLUSTER * 512;
    const u64 clusters = bytes / 512 / SECTORS_PER_CLUSTER + 1;
    const u32 width = clusters < 0xfff0 ? 2 : 4;
    const u64 map_bytes = (clusters * width + 0xfff) & ~0xfffull;
    std::memset(volume, 0, 0x1000);
    std::memcpy(volume, "XTAF", 4);
    put32(volume + 4, volume_id);
    put32(volume + 8, SECTORS_PER_CLUSTER);
    put32(volume + 12, 1);
    std::memset(volume + 0x1000, 0, map_bytes);
    u8 *map = volume + 0x1000;
    if (width == 2) {
        map[0] = 0xff, map[1] = 0xf8, map[2] = 0xff, map[3] = 0xff;
    } else {
        put32(map, 0xfffffff8u);
        put32(map + 4, 0xffffffffu);
    }
    std::memset(volume + 0x1000 + map_bytes, 0xff, CLUSTER);
}
}

// A drive image whose security sector is empty is made ready for the console, as a drive comes from
// the factory with the console's format on it: the security sector in this drive's own strings,
// its sector count and the hash of its (empty) logo area (unsigned: the kernel's check of the signature is hooked,
// core::hook_hdd_security), and empty FATX volumes on the compatibility and data partitions. The
// two caches are left as they are.
static void prepare_blank_drive(u8 *image, u64 bytes) {
    if (bytes < DATA_START + 0x400000 || !blank(image + SECURITY_SECTOR, 0x200)) return;
    u8 *sector = image + SECURITY_SECTOR;
    std::memcpy(sector, SERIAL, 0x14);
    std::memcpy(sector + 0x14, FIRMWARE, 8);
    std::memcpy(sector + 0x1c, MODEL, 0x28);
    const sha1::digest logo = sha1::hash(std::span<const u8>(image + LOGO_AREA, LOGO_BYTES));
    std::memcpy(sector + 0x44, logo.data(), logo.size());
    const u32 sectors = static_cast<u32>(bytes / 512);
    sector[0x58] = u8(sectors), sector[0x59] = u8(sectors >> 8), sector[0x5a] = u8(sectors >> 16), sector[0x5b] = u8(sectors >> 24);
    const u32 id = static_cast<u32>(std::time(nullptr));
    format_fatx(image + COMPAT_START, COMPAT_BYTES, id);
    format_fatx(image + DATA_START, bytes - DATA_START, id + 1);
    std::fprintf(stderr, "[xbox360] hard drive: a blank image prepared: its security sector, FATX on the compatibility "
                         "and data partitions\n");
}

bool core::attach_hard_disk(read_file_buf &file) {
    detach_hard_disk();
    const u64 size = file.reference_only ? file.file_size : file.buf.size;
    if (size < 0x10000 || size % 512) {
        std::fprintf(stderr, "[xbox360] hard drive image %s: %llu bytes is not a drive (whole 512-byte sectors, 64 KB at least)\n",
                     file.name, static_cast<unsigned long long>(size));
        return false;
    }
    char path[1100];
    std::snprintf(path, sizeof path, "%s/%s", file.path, file.name);
    std::string error;
    if (!hdd_mapping.map_file(path, file.file_offset, size, true, file.file_offset == 0, error)) {
        std::fprintf(stderr, "[xbox360] hard drive image %s could not be mapped: %s\n", file.name, error.c_str());
        return false;
    }
    ATA::core &drive = sata_hdd.drive;
    drive.image = hdd_mapping.ptr;
    drive.image_size = hdd_mapping.sz;
    drive.identity_serial = SERIAL;
    drive.identity_firmware = FIRMWARE;
    drive.identity_model = MODEL;
    prepare_blank_drive(drive.image, drive.image_size);
    drive.endpoint = ATA::core::endpoint_kind::disk;
    drive.dma_supported = true;
    // The usual translated geometry for a large drive; LBA is what the console uses.
    drive.cyls = 16383, drive.heads = 16, drive.spt = 63;
    sata_hdd.link.device_attached = true;
    std::fprintf(stderr, "[xbox360] hard drive: %s (%llu sectors)\n", file.name, static_cast<unsigned long long>(size / 512));
    return true;
}

void core::detach_hard_disk() {
    sata_hdd.drive.image = nullptr;
    sata_hdd.drive.image_size = 0;
    sata_hdd.link.device_attached = false;
    hdd_mapping.release();
}

} // namespace XBOX360
