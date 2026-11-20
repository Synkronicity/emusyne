#include <algorithm>
#include <cstring>

#include "fatx.h"

namespace fatx {

namespace {

void put_le32(u8 *p, u32 v) {
    p[0] = static_cast<u8>(v);
    p[1] = static_cast<u8>(v >> 8);
    p[2] = static_cast<u8>(v >> 16);
    p[3] = static_cast<u8>(v >> 24);
}

bool power_of_two(u64 v) { return v && !(v & (v - 1)); }

} // namespace

bool format(block_io &io, u64 offset, u64 size, const format_options &options, std::string &error) {
    const u64 cs = static_cast<u64>(options.sectors_per_cluster) * options.sector_bytes;
    if (!power_of_two(options.sectors_per_cluster) || !power_of_two(options.sector_bytes) || cs > (static_cast<u64>(1) << 20)) {
        error = "the cluster size is not one FATX uses";
        return false;
    }
    if (offset > io.size() || size > io.size() - offset) {
        error = "the volume passes the end of the disk";
        return false;
    }
    const u64 raw = size / cs;
    const u32 entry = raw < 65525 ? 2 : 4;
    const u64 table = (raw * entry + 4095) / 4096 * 4096;
    if (raw < 2 || superblock_bytes + table + cs > size) {
        error = "the volume is too small";
        return false;
    }
    std::vector<u8> super(superblock_bytes, 0xFF);
    std::memcpy(super.data(), "FATX", 4);
    put_le32(&super[4], options.volume_id);
    put_le32(&super[8], options.sectors_per_cluster);
    put_le32(&super[12], 1);
    super[16] = 0;
    super[17] = 0;
    // Entry 0 holds the media byte (F8h); entry 1 ends the root directory's chain.
    u8 used[8]{};
    if (entry == 2) {
        used[0] = 0xF8;
        used[1] = 0xFF;
        used[2] = 0xFF;
        used[3] = 0xFF;
    } else {
        put_le32(used, 0xFFFFFFF8);
        put_le32(used + 4, 0xFFFFFFFF);
    }
    bool ok = io.write(offset, super);
    if (!options.zeroed) {
        const std::vector<u8> zeros(std::min<u64>(table, 65536), 0);
        for (u64 at = 0; ok && at < table; at += zeros.size())
            ok = io.write(offset + superblock_bytes + at, {zeros.data(), static_cast<size_t>(std::min<u64>(zeros.size(), table - at))});
    }
    ok = ok && io.write(offset + superblock_bytes, {used, entry * 2u});
    const std::vector<u8> root(cs, 0xFF);
    ok = ok && io.write(offset + superblock_bytes + table, root);
    if (!ok) error = "the volume could not be written";
    return ok;
}

} // namespace fatx
