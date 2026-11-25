#include "chd_loader.h"
#include "chd_source.h"
#include "host_memory.h"
#include <libchdr/chd.h>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>

static i32 chd_type_to_mode(const char *t)
{
    if (!strcmp(t, "AUDIO")) return 0;
    if (!strncmp(t, "MODE2", 5)) return 2;
    return 1;
}

static const i32 CHD_TRACK_PAD = 4;

static void chd_scatter_hunk(chd_load_job &job, uint32_t h)
{
    for (uint32_t u = 0; u < job.units_per_hunk; u++) {
        uint32_t sect_idx = h * job.units_per_hunk + u;
        if (sect_idx >= job.total_sectors) break;
        const uint8_t *src = job.hunk_buf.data() + u * job.unitbytes;
        uint32_t copy_n = (job.unitbytes < 2352u) ? job.unitbytes : 2352u;
        if (job.stream) {
            uint64_t fad; bool write;
            if (job.is_gdrom) {
                while (job.si < job.segs.size() && sect_idx >= job.segs[job.si].file_lba + job.segs[job.si].data_frames) job.si++;
                write = (job.si < job.segs.size() && sect_idx >= job.segs[job.si].file_lba);
                fad = write ? job.segs[job.si].disc_fad + (sect_idx - job.segs[job.si].file_lba) : 0;
            } else { write = true; fad = 150 + sect_idx; }
            if (write && (fad + 1) * 2352 <= job.fad_total) memcpy(job.out + fad * 2352, src, copy_n);
        } else {
            uint8_t *dst = job.merged.data() + sect_idx * 2352;
            memcpy(dst, src, copy_n);
        }
    }
}

bool chd_load_begin(multi_file_set *ROMs, const char *path, chd_load_job &job, chd_async_owner *owner)
{
    job = chd_load_job{};
    job.ROMs = ROMs;
    job.path = path;

    chd_file *chd = nullptr;
    chd_error err = chd_open(path, CHD_OPEN_READ, nullptr, &chd);
    if (err != CHDERR_NONE) {
        printf("[CHD] chd_open failed (%s): error %d\n", path, static_cast<i32>(err));
        return false;
    }
    job.chd = chd;

    const chd_header *hdr = chd_get_header(chd);
    job.hunkbytes = hdr->hunkbytes;
    job.unitbytes = hdr->unitbytes;
    job.hunkcount = hdr->hunkcount;
    if (job.unitbytes == 0) job.unitbytes = 2448;
    job.units_per_hunk = job.hunkbytes / job.unitbytes;

    struct TrackInfo {
        i32 number;
        char type[32];
        char subtype[32];
        i32 frames;
        i32 pregap;
        i32 postgap;
        i32 pad; // GD-ROM: trailing pad/gap frames, incl. the SD->HD gap
        bool is_v2;
    };

    std::vector<TrackInfo> tracks;
    bool is_gdrom = false;
    for (i32 idx = 0; idx < 99; idx++) {
        char meta[256]{};
        uint32_t result_len = 0, result_tag = 0;
        uint8_t result_flags = 0;
        TrackInfo t{};
        char pgtype[32]{}, pgsub[32]{};

        if (CHDERR_NONE == chd_get_metadata(chd, CDROM_TRACK_METADATA2_TAG, static_cast<uint32_t>(idx),
                                            meta, sizeof(meta), &result_len, &result_tag, &result_flags)) {
            t.is_v2 = true;
            sscanf(meta, CDROM_TRACK_METADATA2_FORMAT,
                   &t.number, t.type, t.subtype, &t.frames, &t.pregap, pgtype, pgsub, &t.postgap);
        } else if (CHDERR_NONE == chd_get_metadata(chd, CDROM_TRACK_METADATA_TAG, static_cast<uint32_t>(idx),
                                                   meta, sizeof(meta), &result_len, &result_tag, &result_flags)) {
            sscanf(meta, CDROM_TRACK_METADATA_FORMAT, &t.number, t.type, t.subtype, &t.frames);
        } else if (CHDERR_NONE == chd_get_metadata(chd, GDROM_OLD_METADATA_TAG, static_cast<uint32_t>(idx),
                                                   meta, sizeof(meta), &result_len, &result_tag, &result_flags) ||
                   CHDERR_NONE == chd_get_metadata(chd, GDROM_TRACK_METADATA_TAG, static_cast<uint32_t>(idx),
                                                   meta, sizeof(meta), &result_len, &result_tag, &result_flags)) {
            // "TRACK:%d TYPE:%s SUBTYPE:%s FRAMES:%d PAD:%d PREGAP:%d PGTYPE:%s PGSUB:%s POSTGAP:%d"
            sscanf(meta, GDROM_TRACK_METADATA_FORMAT,
                   &t.number, t.type, t.subtype, &t.frames, &t.pad, &t.pregap, pgtype, pgsub, &t.postgap);
            is_gdrom = true;
        } else {
            break;
        }
        tracks.push_back(t);
    }

    if (tracks.empty()) {
        printf("[CHD] No track metadata found in %s\n", path);
        chd_close(chd);
        job.chd = nullptr;
        return false;
    }
    job.is_gdrom = is_gdrom;
    ROMs->cdda_bigendian = true; // CHD stores CD-audio sectors big-endian

    uint32_t total_sectors = 0;
    for (const auto &t : tracks) {
        uint32_t stored = static_cast<uint32_t>(t.frames);
        stored = (stored + CHD_TRACK_PAD - 1) / CHD_TRACK_PAD * CHD_TRACK_PAD;
        total_sectors += stored;
    }
    job.total_sectors = total_sectors;

    const bool stream = ROMs->prefer_mmap && is_gdrom;
    ROMs->clear();
    uint32_t sector_offset = 0;
    uint32_t disc_fad = 150; // GD-ROM: tracks[i].frames includes the SD->HD gap
    for (const auto &t : tracks) {
        cd_track_desc d{};
        d.track_no = t.number;
        d.mode = chd_type_to_mode(t.type);
        // Cooked types, MODE1 and MODE2_FORM1, store only the 2048-byte user payload at the
        // sector slot start; RAW types, MODE1_RAW/MODE2_RAW, and AUDIO store the full 2352 raw
        // sector.
        d.stored_sector_size = (!strncmp(t.type, "MODE", 4) && !strstr(t.type, "_RAW")) ? 2048 : 2352;
        if (t.is_v2 && t.pregap > 0) {
            d.idx0_file_lba = sector_offset;
            d.idx1_file_lba = sector_offset + static_cast<uint32_t>(t.pregap);
        } else {
            d.idx0_file_lba = sector_offset;
            d.idx1_file_lba = sector_offset;
        }
        if (is_gdrom) {
            d.disc_fad = disc_fad;
            d.data_frames = static_cast<uint32_t>(t.frames - t.pad);
            d.area = (disc_fad >= 45150) ? 1 : 0; // FAD 45150 = LBA 45000 = high-density area
            job.segs.push_back({d.idx1_file_lba, d.disc_fad, d.data_frames});
            disc_fad += static_cast<uint32_t>(t.frames);
        } else {
            d.data_frames = (total_sectors > d.idx1_file_lba) ? (total_sectors - d.idx1_file_lba) : 0;
        }
        ROMs->disc_toc.push_back(d);

        uint32_t stored = static_cast<uint32_t>(t.frames);
        stored = (stored + CHD_TRACK_PAD - 1) / CHD_TRACK_PAD * CHD_TRACK_PAD;
        sector_offset += stored;
    }

    // A plain CD is sequential from FAD 150.
    uint64_t fad_total;
    if (is_gdrom) {
        uint32_t max_fad = 150;
        for (const auto &s : job.segs) { uint32_t e = s.disc_fad + s.data_frames; if (e > max_fad) max_fad = e; }
        fad_total = static_cast<uint64_t>(max_fad) * 2352;
    } else {
        fad_total = static_cast<uint64_t>(150 + total_sectors) * 2352;
    }
    if (fad_total < 74ull * 60 * 75 * 2352) fad_total = 74ull * 60 * 75 * 2352;
    job.fad_total = fad_total;

    if (!is_gdrom) job.segs.push_back({0u, 150u, total_sectors});

    CHD_LOAD_MODE mode = ROMs->chd_mode;
    if (mode == CHD_AUTO) mode = CHD_ASYNC;
    if (mode == CHD_READ_AHEAD) mode = CHD_STREAM;
    if ((mode == CHD_ASYNC || mode == CHD_TO_RAM) && too_large_to_load(fad_total)) {
        mode = CHD_STREAM;
        printf("[CHD] %.1f GB is more than half this computer's memory (%.1f GB): streamed\n",
               static_cast<f64>(fad_total) / (1 << 30), static_cast<f64>(host_physical_memory()) / (1 << 30));
    }
    const bool want_async = owner && (mode == CHD_ASYNC || mode == CHD_TO_DISC || mode == CHD_STREAM);
    if (want_async) {
        chd_async_layout lay{};
        lay.hunkbytes = job.hunkbytes;
        lay.unitbytes = job.unitbytes;
        lay.hunkcount = job.hunkcount;
        lay.units_per_hunk = job.units_per_hunk;
        lay.fad_total = fad_total;
        lay.segs = job.segs;
        const bool file_backed = (mode == CHD_TO_DISC);
        const u32 cache_hunks = (mode == CHD_STREAM) ? CHD_STREAM_CACHE_HUNKS : CHD_ASYNC_FULL;
        const u32 workers = (mode == CHD_STREAM) ? 1u : CHD_ASYNC_AUTO_WORKERS;
        if (chd_async *a = chd_async_create(chd, path, lay, cache_hunks, workers, file_backed)) {
            owner->reset();
            owner->p = a;
            ROMs->disc_rd = chd_async_reader(a);
            job.chd = nullptr;
            job.async = true;
            job.h = job.hunkcount;
            return true;
        }
        printf("[CHD] async reader unavailable (unitbytes %u); decompressing up front\n", job.unitbytes);
    }

    job.hunk_buf.resize(job.hunkbytes);

    if (stream) {
        ROMs->disc_image.prefer_file_backed = true;
        ROMs->disc_image.allocate(fad_total);
        if (ROMs->disc_image.ptr) {
            job.stream = true;
            job.out = ROMs->disc_image.ptr;
            return true;
        }
        ROMs->disc_image.release();
    }

    job.stream = false;
    job.merged.assign(static_cast<size_t>(total_sectors) * 2352, 0);
    return true;
}

bool chd_load_step(chd_load_job &job, uint64_t budget_ns)
{
    if (!job.chd) return true;
    const auto t0 = std::chrono::steady_clock::now();
    chd_file *chd = static_cast<chd_file *>(job.chd);
    while (job.h < job.hunkcount) {
        chd_error err = chd_read(chd, job.h, job.hunk_buf.data());
        if (err != CHDERR_NONE) {
            printf("[CHD] Error reading hunk %u: %d\n", job.h, static_cast<i32>(err));
            job.ok = false;
            job.h = job.hunkcount;
            break;
        }
        chd_scatter_hunk(job, job.h);
        job.h++;
        if (static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - t0) .count()) >= budget_ns)
            break;
    }
    return job.h >= job.hunkcount;
}

bool chd_load_finish(chd_load_job &job)
{
    if (job.async) return job.ok;
    if (job.chd) { chd_close(static_cast<chd_file *>(job.chd)); job.chd = nullptr; }
    if (job.stream) {
        job.ROMs->has_disc_image = true;
    } else {
        job.ROMs->add_from_buf("disc.bin", job.path.c_str(), job.merged.data(), job.merged.size());
    }
    return job.ok;
}

void chd_load_abort(chd_load_job &job)
{
    if (job.chd) { chd_close(static_cast<chd_file *>(job.chd)); job.chd = nullptr; }
    if (job.ROMs) job.ROMs->clear();
    job.merged.clear(); job.merged.shrink_to_fit();
    job.hunk_buf.clear(); job.hunk_buf.shrink_to_fit();
    job.out = nullptr;
    job.ok = false;
}

f32 chd_load_fraction(const chd_load_job &job)
{
    if (job.hunkcount == 0) return 1.0f;
    f32 f = static_cast<f32>(job.h) / static_cast<f32>(job.hunkcount);
    return f < 0.0f ? 0.0f : (f > 1.0f ? 1.0f : f);
}

bool mfs_add_chd_path(multi_file_set *ROMs, const char *path, chd_async_owner *owner)
{
    chd_load_job job;
    if (!chd_load_begin(ROMs, path, job, owner)) return false;
    while (!chd_load_step(job, UINT64_MAX)) {}
    return chd_load_finish(job);
}
