#pragma once

#include "helpers/int.h"

struct disc_reader {
    void *ctx{};
    void (*request_read)(void *ctx, u32 fad, u32 count){};
    const u8 *(*poll_read_done)(void *ctx, u32 fad){};
    const u8 *(*read_blocking)(void *ctx, u32 fad){};
    // an Xbox game partition, 2048-byte sectors
    bool (*read_bytes)(void *ctx, u64 offset, u8 *out, u64 bytes){};
    bool (*write_bytes)(void *ctx, u64 offset, const u8 *in, u64 bytes){};
    // A written disk's FLUSH CACHE: what was written before it made durable.
    bool (*flush)(void *ctx){};
    // Bytes no longer needed: a disk image may give their space back (and they read as zeros if it does).
    bool (*discard)(void *ctx, u64 offset, u64 bytes){};
    u64 bytes{};

    bool active() const { return ctx != nullptr; }
};
