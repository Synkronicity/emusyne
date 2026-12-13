#include <cstdio>
#include <cstring>
#include <span>
#include <string>

#include "xbox360_bus.h"
#include "helpers/fatx/xbox360_content.h"

// The DVD drive on the first SATA port: a disc's game partition, mapped into memory, read by the
// drive's SCSI device (packet commands through the shared ATA core). The frontend finds the game
// partition in a full image (xiso_loader: XGD2 from sector 129824, XGD3 from 16640) or takes an
// XISO whole; the drive reads it from its sector 0, as an authenticated drive reads a game disc.
namespace XBOX360 {

namespace {
// Titles that need their own DVD timing (2 realistic), by default.xex's title ID; -1 the option's.
i32 disc_drive_timing(u32 title_id) {
    switch (title_id) {
    case 0x535107FA: // Deus Ex: Human Revolution - Director's Cut: its loader's DRM check reads past a one-byte chunk
        return 2;    // when its 1 MB stream buffer fills to the brim between drains (reads at once)
    default:
        return -1;
    }
}
std::string hex_title(u32 id) {
    char text[12];
    std::snprintf(text, sizeof text, "%08X", id);
    return text;
}
} // namespace

bool core::insert_disc(read_file_buf &file) {
    eject_disc();
    const u64 size = file.reference_only ? file.file_size : file.buf.size;
    if (!file.reference_only || size < 0x20000 || size % 2048) {
        std::fprintf(stderr, "[xbox360] disc %s: not a disc image the drive can map (a file of whole 2048-byte sectors)\n",
                     file.name);
        return false;
    }
    char path[1100];
    std::snprintf(path, sizeof path, "%s/%s", file.path, file.name);
    std::string error;
    if (!dvd_mapping.map_file(path, file.file_offset, size, false, false, error)) {
        std::fprintf(stderr, "[xbox360] disc %s could not be mapped: %s\n", file.name, error.c_str());
        return false;
    }
    sata_dvd.optical.attach_mapped(dvd_mapping.ptr, dvd_mapping.sz, true);
    sata_dvd.optical.media_changed = true;
    // Its title (default.xex's execution info), for the titles that need their own drive timing.
    xbox360_content::execution title{};
    std::string title_error;
    const u8 *const base = static_cast<const u8 *>(dvd_mapping.ptr);
    const u64 bytes = dvd_mapping.sz;
    const bool titled = xbox360_content::read_disc_title(
        [base, bytes](u64 offset, std::span<u8> out) {
            if (offset > bytes || out.size() > bytes - offset) return false;
            std::memcpy(out.data(), base + offset, out.size());
            return true;
        },
        bytes, title, title_error);
    disc_title_id = titled ? title.title_id : 0;
    title_drive_timing = disc_drive_timing(disc_title_id);
    std::fprintf(stderr, "[xbox360] disc: %s (game partition at byte %llx, %llu sectors)%s%s\n", file.name,
                 static_cast<unsigned long long>(file.file_offset), static_cast<unsigned long long>(size / 2048),
                 titled ? (", title " + hex_title(disc_title_id)).c_str() : "", title_drive_timing == 2 ? ", drive timing realistic" : "");
    apply_drive_timing();
    return true;
}

void core::eject_disc() {
    sata_dvd.optical.close();
    dvd_mapping.release();
    disc_title_id = 0;
    title_drive_timing = -1;
    apply_drive_timing();
}

} // namespace XBOX360
