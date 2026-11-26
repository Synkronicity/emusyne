#pragma once

#include "helpers/int.h"

enum disc_answers {
    DA_failed,
    DA_done,
    DA_started,
};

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
    // A read, or a flush of no bytes, that need not be over when `start` returns: then it is on the reader's thread,
    // one at a time, and `take` says when it is over and has its bytes. One that is never taken is dropped.
    disc_answers (*start)(void *ctx, u64 offset, u8 *out, u64 bytes){};
    disc_answers (*take)(void *ctx, u8 *out, u64 bytes){};
    // A write that need not be taken when it returns: `take`, with no bytes to land, says when it is.
    disc_answers (*start_write)(void *ctx, u64 offset, const u8 *in, u64 bytes){};
    // The machine no longer wants what it started: a write not yet taken is not done.
    void (*drop)(void *ctx){};
    // Bytes no longer needed: a disk image may give their space back (and they read as zeros if it does).
    bool (*discard)(void *ctx, u64 offset, u64 bytes){};
    u64 bytes{};

    bool active() const { return ctx != nullptr; }
};
