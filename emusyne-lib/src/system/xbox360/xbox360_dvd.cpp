#include <cstdio>
#include <cstring>
#include <span>
#include <string>

#include "xbox360_bus.h"
#include "helpers/disc_layout.h"
#include "helpers/fatx/xbox360_content.h"
#include "helpers/host_call.h"
#include "helpers/test_env.h"

// The DVD drive on the first SATA port: a disc's game partition, mapped into memory, read by the
// drive's SCSI device (packet commands through the shared ATA core). The frontend finds the game
// partition in a full image (xiso_loader: XGD2 from sector 129824, XGD3 from 16640) or takes an
// XISO whole; the drive reads it from its sector 0, as an authenticated drive reads a game disc. A game's files in a folder are
// laid out as such a partition by the frontend (folder_disc), and mapped side by side (disc_layout).
namespace XBOX360 {

namespace {
std::string hex_title(u32 id) {
    char text[12];
    std::snprintf(text, sizeof text, "%08X", id);
    return text;
}
} // namespace

bool core::insert_disc(read_file_buf &file, const disc_layout *files) {
    eject_disc();
    if (insert_title(file)) return true; // a title in a package, not a disc
    const u64 size = files ? files->bytes : file.reference_only ? file.file_size : file.buf.size;
    if (!file.reference_only || size < 0x20000 || size % 2048) {
        std::fprintf(stderr, "[xbox360] disc %s: not a disc image the drive can map (a file of whole 2048-byte sectors)\n",
                     file.name);
        return false;
    }
    char path[1100];
    std::snprintf(path, sizeof path, "%s/%s", file.path, file.name);
    std::string error;
    if (files ? !dvd_mapping.map_layout(*files, error) : !dvd_mapping.map_file(path, file.file_offset, size, false, false, error)) {
        std::fprintf(stderr, "[xbox360] disc %s could not be mapped: %s\n", file.name, error.c_str());
        return false;
    }
    sata_dvd.optical.attach_mapped(dvd_mapping.ptr, dvd_mapping.sz, true);
    {
        const std::lock_guard still(xenos_gpu.cp.disc_moves);
        xenos_gpu.cp.disc_image = {static_cast<const u8 *>(dvd_mapping.ptr), static_cast<size_t>(dvd_mapping.sz)};
        xenos_gpu.cp.disc_looked = [this](u64 from, u64 bytes) { dvd_mapping.forget(from, bytes); };
        xenos_gpu.cp.disc_needed = [this](u64 from, u64 to) { return to > from && dvd_mapping.need(from, to - from) ? dvd_mapping.next_file(to - 1) : 0; };
    }
    sata_dvd.optical.read_context = this;
    sata_dvd.optical.read_at = [](void *context, u64 offset, u8 *out, u64 bytes) {
        // (On the host: a file may be opened for it.)
        struct copy { const simplebuf8 &disc; u64 offset; u8 *out; u64 bytes; bool there; } all{static_cast<core *>(context)->dvd_mapping, offset, out, bytes, false};
        if (offset > all.disc.sz || bytes > all.disc.sz - offset) return false;
        host_call([](void *of) {
            copy &c = *static_cast<copy *>(of);
            c.there = c.disc.need(c.offset, c.bytes);
            if (c.there) std::memcpy(c.out, static_cast<const u8 *>(c.disc.ptr) + c.offset, static_cast<size_t>(c.bytes));
            return 0;
        }, &all);
        return all.there;
    };
    // XBOX360_DISC_THREAD=0: every read copied out of the mapping as it is asked for, as before 2026-12-22.
    if (!(test_env("XBOX360_DISC_THREAD") && test_env("XBOX360_DISC_THREAD")[0] == '0')) {
        disc_reads.open(static_cast<const u8 *>(dvd_mapping.ptr), dvd_mapping.sz,
                        [](void *context) {
                            auto *self = static_cast<core *>(context);
                            self->disc_came.store(true, std::memory_order_release);
                            self->free_wake(DEVICE);
                        },
                        this, [](void *context, u64 offset, u64 count) { return static_cast<core *>(context)->dvd_mapping.need(offset, count); });
        sata_dvd.optical.start_at = [](void *context, u64 offset, u8 *out, u64 bytes) {
            auto *self = static_cast<core *>(context);
            return self->disc_reads.start(offset, out, bytes, !self->free_running.load(std::memory_order_acquire));
        };
        sata_dvd.optical.take_at = [](void *context, u8 *out, u64 bytes) { return static_cast<core *>(context)->disc_reads.take(out, bytes); };
    }
    sata_dvd.optical.media_changed = true;
    // Its title (default.xex's execution info), for the titles that need their own drive timing.
    xbox360_content::execution title{};
    std::string title_error;
    const u64 bytes = dvd_mapping.sz;
    const bool titled = xbox360_content::read_disc_title(
        [this, bytes](u64 offset, std::span<u8> out) {
            if (offset > bytes || out.size() > bytes - offset || !dvd_mapping.need(offset, out.size())) return false;
            std::memcpy(out.data(), static_cast<const u8 *>(dvd_mapping.ptr) + offset, out.size());
            return true;
        },
        bytes, title, title_error);
    disc_title_id = titled ? title.title_id : 0;
    const title_quirks quirks = quirks_of(disc_title_id);
    title_drive_timing = quirks.drive_timing;
    title_disk_us = quirks.disk_us;
    // XBOX360_TITLE_FIXES=0 (a test's): the game's code as its disc has it.
    title_fixes = test_env("XBOX360_TITLE_FIXES") && test_env("XBOX360_TITLE_FIXES")[0] == '0' ? std::span<const title_fix>{} : quirks.fixes;
    title_fixes_made.store(0, std::memory_order_relaxed);
    title_fixes_from = frames;
    std::fprintf(stderr, "[xbox360] disc: %s (game partition at byte %llx, %llu sectors)%s%s%s\n", file.name,
                 static_cast<unsigned long long>(file.file_offset), static_cast<unsigned long long>(size / 2048),
                 titled ? (", title " + hex_title(disc_title_id)).c_str() : "", title_drive_timing == 2 ? ", drive timing realistic" : "",
                 title_fixes.empty() ? "" : ", fixes to its code");
    apply_drive_timing();
    return true;
}

void core::eject_disc() {
    {
        const std::lock_guard still(xenos_gpu.cp.disc_moves);
        xenos_gpu.cp.disc_image = {};
        xenos_gpu.cp.disc_looked = {};
        xenos_gpu.cp.disc_needed = {};
    }
    disc_reads.close();
    disc_came.store(false, std::memory_order_relaxed);
    sata_dvd.optical.close();
    dvd_mapping.release();
    start_title_path.clear();
    disc_title_id = 0;
    title_drive_timing = -1;
    title_disk_us = 0;
    title_fixes = {};
    apply_drive_timing();
}

} // namespace XBOX360
