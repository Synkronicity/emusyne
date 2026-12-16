#pragma once
#include <cstddef>
namespace whp::heap_memory {
bool initialize(size_t capacity = 4ull << 30);
bool register_allocations();
size_t release_free();
// The arena's use: its blocks (one mimalloc segment each), those claimed, those claimed by segments their threads left
// behind, and the bytes committed in it.
struct arena_use {
    size_t blocks, claimed, block_bytes, abandoned, committed, reserved;
    unsigned long last_commit_error;
};
arena_use use();
}
