#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#include "helpers/sha1.h"
#include "xbox360_bus.h"
#include "xbox360_hdd.h"

// The hard disk on the second SATA port: a raw image of the drive mapped into memory, the drive
// reporting it (the shared ATA core), and its link showing a device.
//
// Sources (documentation only): the retail drive's fixed layout and its security sector from the
// Free60 wiki (FATX, HDD) and aerosoul94's partition tables per kernel (1888's: Cache0 at sector
// 0x400, Cache1 0x400400, the dump partition 0x800400, the compatibility partition 0x907580 of
// 0x80000 sectors, Partition1 0x987580 to the end); the security sector's fields, confirmed on
// published dumps (wurthless-elektroniks/secsec360); the 360's FATX ("XTAF", big-endian) from the
// Free60 wiki and aerosoul94's write-up.
namespace XBOX360::hdd {
const char SERIAL[21] = "        EMUSYNE36001", FIRMWARE[9] = "1.0     ",
           MODEL[41] = "EMUSYNE 360 HARD DRIVE                  ";
namespace {
// The logo area (LOGO_AREA, LOGO_BYTES): its size word and image, which the 1888 kernel hashes
// (SHA-1) and compares with the hash in the security sector (0x800773A0, through the drive request
// at 0x800DD738). A retail drive carries Microsoft's logo there; an emulated one leaves it empty and
// carries the hash of that.
constexpr u32 SECTORS_PER_CLUSTER = 0x20, CLUSTER = SECTORS_PER_CLUSTER * 512;

void put32(u8 *p, u32 v) { p[0] = u8(v >> 24), p[1] = u8(v >> 16), p[2] = u8(v >> 8), p[3] = u8(v); }
u32 get32(const u8 *p) { return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3]; }

bool blank(const u8 *p, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (p[i]) return false;
    return true;
}

// A FATX volume's chain map: an entry per cluster and one more, 2 bytes each below 0xFFF0
// clusters, else 4, rounded up to 4 KB.
struct map_shape {
    u32 width;
    u64 bytes;
};
map_shape shape_of(u64 volume_bytes) {
    const u64 clusters = volume_bytes / 512 / SECTORS_PER_CLUSTER + 1;
    const u32 width = clusters < 0xfff0 ? 2 : 4;
    return {width, (clusters * width + 0xfff) & ~0xfffull};
}

// An empty FATX volume: its header ("XTAF", a volume ID, 32 sectors a cluster, the root at
// cluster 1), the chain map with entry 0 the media mark and the root's chain ended, and the root's
// cluster of 0xFF (no entries).
void format_fatx(u8 *volume, u64 bytes, u32 volume_id) {
    const map_shape m = shape_of(bytes);
    std::memset(volume, 0, 0x1000);
    std::memcpy(volume, "XTAF", 4);
    put32(volume + 4, volume_id);
    put32(volume + 8, SECTORS_PER_CLUSTER);
    put32(volume + 12, 1);
    std::memset(volume + 0x1000, 0, m.bytes);
    u8 *map = volume + 0x1000;
    if (m.width == 2) {
        map[0] = 0xff, map[1] = 0xf8, map[2] = 0xff, map[3] = 0xff;
    } else {
        put32(map, 0xfffffff8u);
        put32(map + 4, 0xffffffffu);
    }
    std::memset(volume + 0x1000 + m.bytes, 0xff, CLUSTER);
}

bool fatx_ok(const u8 *volume, u64 bytes, const char *name, char *why, size_t why_size) {
    const map_shape m = shape_of(bytes);
    if (std::memcmp(volume, "XTAF", 4)) return std::snprintf(why, why_size, "%s: no XTAF header", name), false;
    if (get32(volume + 8) != SECTORS_PER_CLUSTER || get32(volume + 12) != 1)
        return std::snprintf(why, why_size, "%s: not 32 sectors a cluster with the root at cluster 1", name), false;
    const u8 *map = volume + 0x1000;
    const bool marks = m.width == 2 ? (map[0] == 0xff && map[1] == 0xf8 && map[2] == 0xff && map[3] == 0xff)
                                    : (get32(map) == 0xfffffff8u && get32(map + 4) == 0xffffffffu);
    if (!marks) return std::snprintf(why, why_size, "%s: the chain map's media mark or root chain end missing", name), false;
    const u8 *root = volume + 0x1000 + m.bytes;
    for (u32 i = 0; i < CLUSTER; ++i)
        if (root[i] != 0xff) return std::snprintf(why, why_size, "%s: the root directory not empty", name), false;
    return true;
}
} // namespace

// A drive image whose security sector is empty is made ready for the console, as a drive comes from
// the factory with the console's format on it: the security sector in this drive's own strings,
// its sector count and the hash of its (empty) logo area (unsigned: the kernel's check of the
// signature is hooked: xbox360_patches.h, "hard drive security sector"), and empty FATX volumes on the compatibility and
// data partitions. The two 2 GB caches are FATX volumes too, which the kernel mounts as Cache0
// and Cache1 (aerosoul94's 1888 table: the partitions it mounts; Free60's HDD page); either still
// all zeros, on this or an older image, gets an empty one.
u32 prepare_drive(u8 *image, u64 bytes, u32 volume_id) {
    if (bytes < MIN_BYTES) return 0;
    u32 did = 0;
    if (blank(image + SECURITY_SECTOR, 0x200)) {
        u8 *sector = image + SECURITY_SECTOR;
        std::memcpy(sector, SERIAL, 0x14);
        std::memcpy(sector + 0x14, FIRMWARE, 8);
        std::memcpy(sector + 0x1c, MODEL, 0x28);
        const sha1::digest logo = sha1::hash(std::span<const u8>(image + LOGO_AREA, LOGO_BYTES));
        std::memcpy(sector + 0x44, logo.data(), logo.size());
        const u32 sectors = static_cast<u32>(bytes / 512);
        sector[0x58] = u8(sectors), sector[0x59] = u8(sectors >> 8), sector[0x5a] = u8(sectors >> 16), sector[0x5b] = u8(sectors >> 24);
        format_fatx(image + COMPAT_START, COMPAT_BYTES, volume_id);
        format_fatx(image + DATA_START, bytes - DATA_START, volume_id + 1);
        did |= PREPARED_SECURITY | PREPARED_COMPAT | PREPARED_DATA;
    }
    if (blank(image + CACHE0_START, 0x1000)) format_fatx(image + CACHE0_START, CACHE_BYTES, volume_id + 2), did |= PREPARED_CACHE0;
    if (blank(image + CACHE1_START, 0x1000)) format_fatx(image + CACHE1_START, CACHE_BYTES, volume_id + 3), did |= PREPARED_CACHE1;
    return did;
}

bool verify_drive(const u8 *image, u64 bytes, char *why, size_t why_size) {
    if (bytes < MIN_BYTES) return std::snprintf(why, why_size, "smaller than the layout needs"), false;
    const u8 *sector = image + SECURITY_SECTOR;
    if (std::memcmp(sector, SERIAL, 0x14) || std::memcmp(sector + 0x14, FIRMWARE, 8) || std::memcmp(sector + 0x1c, MODEL, 0x28))
        return std::snprintf(why, why_size, "the security sector's strings are not the drive's"), false;
    const u32 sectors = u32(sector[0x58]) | u32(sector[0x59]) << 8 | u32(sector[0x5a]) << 16 | u32(sector[0x5b]) << 24;
    if (sectors != static_cast<u32>(bytes / 512)) return std::snprintf(why, why_size, "the security sector's sector count"), false;
    const sha1::digest logo = sha1::hash(std::span<const u8>(image + LOGO_AREA, LOGO_BYTES));
    if (std::memcmp(sector + 0x44, logo.data(), logo.size()))
        return std::snprintf(why, why_size, "the logo area's hash is not the security sector's"), false;
    return fatx_ok(image + CACHE0_START, CACHE_BYTES, "Cache0", why, why_size) &&
           fatx_ok(image + CACHE1_START, CACHE_BYTES, "Cache1", why, why_size) &&
           fatx_ok(image + COMPAT_START, COMPAT_BYTES, "the compatibility partition", why, why_size) &&
           fatx_ok(image + DATA_START, bytes - DATA_START, "the data partition", why, why_size);
}
} // namespace XBOX360::hdd

namespace XBOX360 {
using namespace hdd;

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
    if (const u32 did = prepare_drive(drive.image, drive.image_size, static_cast<u32>(std::time(nullptr))))
        std::fprintf(stderr, "[xbox360] hard drive: prepared%s%s%s%s\n", (did & PREPARED_SECURITY) ? " its security sector," : "",
                     (did & PREPARED_COMPAT) ? " FATX on the compatibility and data partitions," : "",
                     (did & PREPARED_CACHE0) ? " Cache0 (FATX)," : "", (did & PREPARED_CACHE1) ? " Cache1 (FATX)" : "");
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
