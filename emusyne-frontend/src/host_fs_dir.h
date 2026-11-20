#pragma once

#include <cstdio>
#include <string>

#include "helpers/host_fs.h"

struct host_fs_dir {
    static constexpr u32 max_handles = 32;

    std::string root;
    bool read_only{true};
    FILE *handles[max_handles]{};

    ~host_fs_dir();
    host_fs iface();

private:
    [[nodiscard]] bool resolve(const char *rel, std::string &out) const;
    [[nodiscard]] bool host_of(const char *rel, std::string &out) const;

    static void *cb_open_find(void *ctx, const char *dir, const char *pattern);
    static bool cb_next_find(void *ctx, void *it, host_fs_entry *out);
    static void cb_close_find(void *ctx, void *it);
    static bool cb_stat(void *ctx, const char *path, host_fs_stat *out);
    static i32 cb_open(void *ctx, const char *path, bool writable);
    static i32 cb_create(void *ctx, const char *path);
    static u32 cb_read(void *ctx, i32 h, u64 off, u8 *dst, u32 len);
    static u32 cb_write(void *ctx, i32 h, u64 off, const u8 *src, u32 len);
    static bool cb_truncate(void *ctx, i32 h, u64 len);
    static void cb_close(void *ctx, i32 h);
    static bool cb_unlink(void *ctx, const char *path);
    static bool cb_rename(void *ctx, const char *from, const char *to);
    static bool cb_mkdir(void *ctx, const char *path);
    static bool cb_rmdir(void *ctx, const char *path);
    static bool cb_space(void *ctx, u64 *free_bytes, u64 *total_bytes);
};
