#pragma once
#include "helpers/disc_reader.h"
#include "chd_loader.h"
#include <vector>

// chd_read is not reentrant on one handle.

struct chd_async_layout {
    u32 hunkbytes{}, unitbytes{}, hunkcount{}, units_per_hunk{};
    u64 fad_total{};
    std::vector<chd_load_seg> segs;
};

struct chd_async;

chd_async *chd_async_create(void *chd0, const char *path, const chd_async_layout &lay,
                            u32 cache_hunks, u32 workers, bool file_backed);
void chd_async_destroy(chd_async *a);
disc_reader chd_async_reader(chd_async *a);
f32 chd_async_fraction(const chd_async *a);

struct chd_async_owner {
    chd_async *p{};
    chd_async_owner() = default;
    chd_async_owner(const chd_async_owner &) = delete;
    chd_async_owner &operator=(const chd_async_owner &) = delete;
    ~chd_async_owner() { reset(); }
    void reset() { if (p) { chd_async_destroy(p); p = nullptr; } }
};

static constexpr u32 CHD_ASYNC_FULL = 0;
static constexpr u32 CHD_ASYNC_AUTO_WORKERS = 0;
static constexpr u32 CHD_STREAM_CACHE_HUNKS = 4;
