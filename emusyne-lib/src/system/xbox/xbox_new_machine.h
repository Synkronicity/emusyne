#pragma once
#include "helpers/disk_piece.h"
#include "helpers/int.h"
#include <ctime>
#include <string>
#include <vector>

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
}
