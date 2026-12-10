#pragma once
#include "helpers/disk_piece.h"
#include "helpers/int.h"
#include <ctime>
#include <string>
#include <vector>

namespace fatx { struct block_io; }

namespace XBOX {
extern const u8 stub_dashboard[];
extern const u64 stub_dashboard_bytes;

struct disk_stamps {
    u32 volume_id{};
    u32 stamp{};
};
// FATX keeps local date and time, years from 2000.
u32 fatx_time(std::time_t seconds);
disk_stamps stamps_at(std::time_t seconds);

// A new machine's hard disk: 8 GiB, retail.
constexpr u64 new_disk_bytes = static_cast<u64>(8) << 30;
// C: holding the dashboard, xboxdash.xbe, and E: the TDATA and UDATA folders.
bool new_disk(const disk_stamps &stamps, std::vector<disk_piece> &pieces, std::string &error);
// A disk Emusyne made before 11-27 holds the stand-in dashboard only as C:\xboxdash.xbe, at the stub's own
// certificate version: an Xbox Live title then runs its disc's dashboard update, which needs the console
// dashboard's fonts (Phantasy Star Online bug-checks). Such a disk gets new_disk's layout; any other C: is
// left alone. `note` says what was done, empty when nothing was.
bool refresh_stand_in_dashboard(fatx::block_io &io, std::time_t now, std::string &note);
// xemu's placeholder dashboard (the xemu-hdd-image's C:\xboxdash.xbe, 172032 bytes): it only says that no
// dashboard is installed. Whether C: holds it.
bool xemu_placeholder_dashboard(fatx::block_io &io);
// It kept as C:\xboxdash.xbe.xemu, and the stand-in dashboard written as new_disk writes it: C:\xboxdash.xbe, and
// C:\XODASH\xonlinedash.xbe when the disk has none.
bool replace_xemu_placeholder_dashboard(fatx::block_io &io, std::time_t now, std::string &error);
}
