#pragma once

#include "helpers/int.h"

struct host_fs_stat {
    u64 size;
    u32 date; // FAT-style: year-1980:7 month:4 day:5
    u32 time; // FAT-style: hour:5 min:6 sec/2:5
    bool is_dir;
    bool read_only;
};

struct host_fs_entry {
    char name[13]; // 8.3, uppercase, NUL-terminated
    host_fs_stat st;
};

struct host_fs {
    void *ctx{};

    // pattern is a DOS wildcard matched case-insensitively against the 8.3 name.
    void *(*open_find)(void *ctx, const char *dir, const char *pattern){};
    bool (*next_find)(void *ctx, void *it, host_fs_entry *out){};
    void (*close_find)(void *ctx, void *it){};

    bool (*stat)(void *ctx, const char *path, host_fs_stat *out){};

    i32 (*open)(void *ctx, const char *path, bool writable){};
    i32 (*create)(void *ctx, const char *path){};
    u32 (*read)(void *ctx, i32 h, u64 off, u8 *dst, u32 len){};
    u32 (*write)(void *ctx, i32 h, u64 off, const u8 *src, u32 len){};
    bool (*truncate)(void *ctx, i32 h, u64 len){};
    void (*close)(void *ctx, i32 h){};

    bool (*unlink)(void *ctx, const char *path){};
    bool (*rename)(void *ctx, const char *from, const char *to){};
    bool (*mkdir)(void *ctx, const char *path){};
    bool (*rmdir)(void *ctx, const char *path){};

    bool (*space)(void *ctx, u64 *free_bytes, u64 *total_bytes){};

    [[nodiscard]] bool active() const { return open_find != nullptr; }
};
