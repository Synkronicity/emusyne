#include <algorithm>
#include <vector>

#include "helpers/fatx/fatx.h"
#include "helpers/fatx/xbox_saves.h"

#include "xbox_new_machine.h"

// The disk is 8 GiB with the retail partitions at their fixed offsets: the refurbishment sector,
// caches X, Y and Z, system C and data E, each a FATX volume of 16 KiB clusters; the kernel keeps
// no partition table.
namespace XBOX {
namespace {
constexpr u64 sector_bytes = 512;

// The stand-in dashboard as the disk holds it: twice, as C:\xboxdash.xbe and as the Xbox Live dashboard
// C:\XODASH\xonlinedash.xbe. A title's Xbox Live library runs its disc's dashboard update when either
// one's certificate version is below the update's (Phantasy Star Online's dashupdate.xbe: 10027100h), and
// the update draws with the console dashboard's fonts, which the stand-in does not have. So both copies
// carry a version no update's is above, whether a title compares it signed or unsigned.
std::vector<u8> stand_in_dashboard() {
    std::vector<u8> image(stub_dashboard, stub_dashboard + stub_dashboard_bytes);
    const auto u32_at = [&](size_t at) {
        return static_cast<u32>(image[at]) | static_cast<u32>(image[at + 1]) << 8 |
               static_cast<u32>(image[at + 2]) << 16 | static_cast<u32>(image[at + 3]) << 24;
    };
    // The XBE header: its base address at 104h, its certificate's address at 118h; the certificate's version
    // at ACh.
    constexpr u32 newest_version = 0x7fffffff;
    const u32 base = u32_at(0x104), certificate = u32_at(0x118);
    const u64 version_at = static_cast<u64>(certificate) - base + 0xac;
    if (certificate >= base && version_at + 4 <= image.size())
        for (u32 n = 0; n < 4; ++n) image[version_at + n] = static_cast<u8>(newest_version >> (8 * n));
    return image;
}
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
        if (ok && p.letter == 'C') {
            const std::vector<u8> dashboard = stand_in_dashboard();
            ok = v.write_file("xboxdash.xbe", dashboard, stamp) && v.make_directory("XODASH", stamp) &&
                 v.write_file("XODASH/xonlinedash.xbe", dashboard, stamp);
        }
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

bool refresh_stand_in_dashboard(fatx::block_io &io, std::time_t now, std::string &note) {
    note.clear();
    fatx::volume c;
    if (!io.writable() || !c.open_partition(io, 'C')) return true;
    std::vector<u8> dashboard, online;
    if (!c.read("xboxdash.xbe", dashboard)) return true;
    const std::vector<u8> stand_in = stand_in_dashboard();
    const bool old_stub = dashboard.size() == stub_dashboard_bytes && std::equal(dashboard.begin(), dashboard.end(), stub_dashboard);
    if (!old_stub && dashboard != stand_in) return true; // a console's own dashboard
    if (!old_stub && c.read("XODASH/xonlinedash.xbe", online) && online == stand_in) return true;
    const disk_stamps stamps = stamps_at(now);
    const fatx::times stamp{stamps.stamp, stamps.stamp, stamps.stamp};
    fatx::entry folder;
    const bool ok = c.write_file("xboxdash.xbe", stand_in, stamp) &&
                    (c.stat("XODASH", folder) || c.make_directory("XODASH", stamp)) &&
                    c.write_file("XODASH/xonlinedash.xbe", stand_in, stamp) && c.flush();
    note = ok ? "a disk made before the Xbox Live dashboard: its stand-in dashboard is now both dashboards"
              : "a disk made before the Xbox Live dashboard could not take the new one: " + c.error();
    return ok;
}
namespace {
constexpr u64 xemu_placeholder_bytes = 172032;
constexpr const char *xemu_placeholder_sha256 = "338e6e203d9f1db5f2c1d976b8969af42049c32e1a65ac0347fbc6efcf5bd7c6";

bool placeholder(fatx::volume &c) {
    fatx::entry file;
    std::vector<u8> dashboard;
    return c.stat("xboxdash.xbe", file) && file.size == xemu_placeholder_bytes && c.read("xboxdash.xbe", dashboard) &&
           xbox_saves::sha256_hex(dashboard) == xemu_placeholder_sha256;
}
} // namespace

bool xemu_placeholder_dashboard(fatx::block_io &io) {
    fatx::volume c;
    return c.open_partition(io, 'C') && placeholder(c);
}

bool replace_xemu_placeholder_dashboard(fatx::block_io &io, std::time_t now, std::string &error) {
    error.clear();
    fatx::volume c;
    if (!io.writable() || !c.open_partition(io, 'C')) {
        error = io.writable() ? "its C: drive cannot be read" : "the disk cannot be written";
        return false;
    }
    if (!placeholder(c)) {
        error = "its dashboard is not xemu's placeholder";
        return false;
    }
    const disk_stamps stamps = stamps_at(now);
    const fatx::times stamp{stamps.stamp, stamps.stamp, stamps.stamp};
    const std::vector<u8> stand_in = stand_in_dashboard();
    fatx::entry there;
    bool ok = (!c.stat("xboxdash.xbe.xemu", there) || c.remove("xboxdash.xbe.xemu")) &&
              c.rename("xboxdash.xbe", "xboxdash.xbe.xemu") && c.write_file("xboxdash.xbe", stand_in, stamp);
    if (ok && !c.stat("XODASH/xonlinedash.xbe", there))
        ok = (c.stat("XODASH", there) || c.make_directory("XODASH", stamp)) &&
             c.write_file("XODASH/xonlinedash.xbe", stand_in, stamp);
    ok = ok && c.flush();
    if (!ok) error = c.error();
    return ok;
}
}
