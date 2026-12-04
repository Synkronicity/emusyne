#include <cstdio>
#include <string>

#include "xbox360_bus.h"

// The DVD drive on the first SATA port: a disc's game partition, mapped into memory, read by the
// drive's SCSI device (packet commands through the shared ATA core). The frontend finds the game
// partition in a full image (xiso_loader: XGD2 from sector 129824, XGD3 from 16640) or takes an
// XISO whole; the drive reads it from its sector 0, as an authenticated drive reads a game disc.
namespace XBOX360 {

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
    std::fprintf(stderr, "[xbox360] disc: %s (game partition at byte %llx, %llu sectors)\n", file.name,
                 static_cast<unsigned long long>(file.file_offset), static_cast<unsigned long long>(size / 2048));
    return true;
}

void core::eject_disc() {
    sata_dvd.optical.close();
    dvd_mapping.release();
}

} // namespace XBOX360
