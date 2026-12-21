#pragma once
#include <cstddef>
#include <functional>

#include "helpers/int.h"

// The hard drive image's preparation (xbox360_hdd.cpp): a blank image made into a drive as the
// factory leaves one, and a check of what that preparation wrote.
namespace XBOX360::hdd {

// The 1888 kernel's fixed layout (aerosoul94's partition table for it; Free60's HDD page): the
// security sector, the logo area the kernel hashes, the two 2 GB caches, the compatibility
// partition, and the data partition to the drive's end.
constexpr u64 SECURITY_SECTOR = 0x2000, LOGO_AREA = 0x2200, LOGO_BYTES = 3072;
constexpr u64 CACHE0_START = 0x400ull * 512, CACHE1_START = 0x400400ull * 512, CACHE_BYTES = 0x400000ull * 512;
constexpr u64 COMPAT_START = 0x120EB0000ull, COMPAT_BYTES = 0x10000000ull, DATA_START = 0x130EB0000ull;
// The smallest image prepared: the data partition at least 4 MB.
constexpr u64 MIN_BYTES = DATA_START + 0x400000;

// The drive's own IDENTIFY strings, which its security sector repeats.
extern const char SERIAL[21], FIRMWARE[9], MODEL[41];

// What prepare did, as bits.
enum : u32 { PREPARED_SECURITY = 1, PREPARED_COMPAT = 2, PREPARED_DATA = 4, PREPARED_CACHE0 = 8, PREPARED_CACHE1 = 16 };

// A blank image (its security sector all zeros) gets its security sector, the hash of its empty
// logo area and empty FATX volumes on the compatibility and data partitions. Either cache whose
// header is still all zeros (on any image) gets an empty FATX volume. volume_id numbers the
// volumes (volume_id, + 1, ...). Returns what it did.
u32 prepare_drive(u8 *image, u64 bytes, u32 volume_id);
// The same through a reader: the drive's bytes read and written by offset (a QCOW2 image's), each
// region the preparation looks at or writes read into memory, made there and written back.
struct drive_io {
    std::function<bool(u64 offset, u8 *out, u64 bytes)> read;
    std::function<bool(u64 offset, const u8 *in, u64 bytes)> write;
};
u32 prepare_drive(const drive_io &io, u64 bytes, u32 volume_id);

// The checks a prepared image passes: the security sector's strings and sector count, its logo
// hash against the logo area, and each FATX volume's header, chain map start and empty root.
// False with `why` naming the first that fails.
bool verify_drive(const u8 *image, u64 bytes, char *why, size_t why_size);

} // namespace XBOX360::hdd
