#include <algorithm>
#include <vector>

#include "helpers/fatx/fatx.h"

#include "xbox_new_machine.h"

// The disk is 8 GiB with the retail partitions at their fixed offsets: the refurbishment sector,
// caches X, Y and Z, system C and data E, each a FATX volume of 16 KiB clusters; the kernel keeps
// no partition table.
namespace XBOX {
namespace {
constexpr u64 sector_bytes = 512;
}

u32 fatx_time(std::time_t seconds) {
    const std::time_t clamped = std::max<std::time_t>(seconds, 946684800);
    std::tm t{};
#if defined(_WIN32)
    localtime_s(&t, &clamped);
#else
    localtime_r(&clamped, &t);
#endif
    return fatx::encode_time({static_cast<u32>(t.tm_year + 1900), static_cast<u32>(t.tm_mon + 1),
                              static_cast<u32>(t.tm_mday), static_cast<u32>(t.tm_hour), static_cast<u32>(t.tm_min),
                              static_cast<u32>(t.tm_sec)});
}

disk_stamps stamps_at(std::time_t seconds) { return {static_cast<u32>(seconds), fatx_time(seconds)}; }

bool new_disk(const disk_stamps &stamps, std::vector<disk_piece> &pieces, std::string &error) {
    pieces.clear();
    fatx::piece_io disk(new_disk_bytes);
    // The refurbishment record the kernel counts power cycles in.
    const u8 refurbished[16]{'B', 'R', 'F', 'R'};
    bool ok = disk.write(3 * sector_bytes, refurbished);
    const fatx::times stamp{stamps.stamp, stamps.stamp, stamps.stamp};
    for (u32 n = 0; ok && n < std::size(fatx::retail_partitions); ++n) {
        const fatx::partition &p = fatx::retail_partitions[n];
        fatx::format_options options;
        options.volume_id = stamps.volume_id + n;
        options.zeroed = true;
        fatx::volume v;
        ok = fatx::format(disk, p.offset, p.size, options, error) && v.open(disk, p.offset, p.size, fatx::hdd_sector_bytes);
        if (ok && p.letter == 'C')
            ok = v.write_file("xboxdash.xbe", {stub_dashboard, static_cast<size_t>(stub_dashboard_bytes)}, stamp);
        // Saves (UDATA) and title data (TDATA) live on E:, as a formatted drive has them.
        if (ok && p.letter == 'E') ok = v.make_directory("TDATA", stamp) && v.make_directory("UDATA", stamp);
        if (!ok && error.empty()) error = v.error();
    }
    if (!ok) {
        error = "The new machine's disk could not be laid out: " + error;
        return false;
    }
    pieces = disk.pieces();
    return true;
}
}
