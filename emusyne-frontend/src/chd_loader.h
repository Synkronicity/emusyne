#pragma once
#include "helpers/buf.h"
#include <cstdint>
#include <string>
#include <vector>

struct chd_load_seg { uint32_t file_lba, disc_fad, data_frames; };

struct chd_async_owner;

struct chd_load_job {
    multi_file_set *ROMs = nullptr;
    void *chd = nullptr;
    std::string path;
    bool ok = true;
    bool stream = false;
    bool async = false;
    bool is_gdrom = false;
    uint32_t hunkbytes = 0, unitbytes = 0, hunkcount = 0, units_per_hunk = 0;
    uint32_t total_sectors = 0;
    uint64_t fad_total = 0;
    uint32_t h = 0;
    size_t si = 0;
    std::vector<uint8_t> hunk_buf;
    std::vector<uint8_t> merged;
    std::vector<chd_load_seg> segs;
    uint8_t *out = nullptr;
};

bool chd_load_begin(multi_file_set *ROMs, const char *path, chd_load_job &job, chd_async_owner *owner = nullptr);
bool chd_load_step(chd_load_job &job, uint64_t budget_ns);
bool chd_load_finish(chd_load_job &job);
void chd_load_abort(chd_load_job &job);
f32 chd_load_fraction(const chd_load_job &job);

bool mfs_add_chd_path(multi_file_set *ROMs, const char *path, chd_async_owner *owner = nullptr);
