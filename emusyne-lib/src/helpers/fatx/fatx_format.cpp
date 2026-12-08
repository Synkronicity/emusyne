#include <algorithm>
#include <cstring>

#include "fatx.h"

namespace fatx {

namespace {

void put32(u8 *p, u32 v, bool big) {
    for (u32 i = 0; i < 4; ++i) p[big ? 3 - i : i] = static_cast<u8>(v >> 8 * i);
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
    // As volume::open sums it. A 360 volume's header past its fields is zeros, as the emulator's own
    // drive preparation (xbox360_hdd.cpp) writes it and the 17559 kernel reads it.
    const bool big = options.kind == family::xbox360;
    const u64 raw = size / cs, entries = big ? raw + 1 : raw;
    const u32 entry = entries < (big ? 0xFFF0u : 65525u) ? 2 : 4;
    const u64 table = (entries * entry + 4095) / 4096 * 4096;
    if (raw < 2 || superblock_bytes + table + cs > size) {
        error = "the volume is too small";
        return false;
    }
    std::vector<u8> super(superblock_bytes, big ? 0x00 : 0xFF);
    std::memcpy(super.data(), big ? "XTAF" : "FATX", 4);
    put32(&super[4], options.volume_id, big);
    put32(&super[8], options.sectors_per_cluster, big);
    put32(&super[12], 1, big);
    super[16] = 0;
    super[17] = 0;
    // Entry 0 holds the media byte (F8h); entry 1 ends the root directory's chain.
    u8 used[8]{};
    if (entry == 2) {
        const u8 media[2]{0xF8, 0xFF};
        used[0] = media[big];
        used[1] = media[!big];
        used[2] = 0xFF;
        used[3] = 0xFF;
    } else {
        put32(used, 0xFFFFFFF8, big);
        put32(used + 4, 0xFFFFFFFF, big);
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
