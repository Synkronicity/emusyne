#pragma once
// The process host's mapping on Windows, mmap-shaped: mapping.h calls it as POSIX's mmap. A backing
// is a section, named by a small id. Reservations are placeholders where the system has them
// (Windows 10), so a section's view can map at a fixed address inside one and leave it again with
// the address still reserved.
#include <cstddef>
#include <cstdint>
#include "helpers/int.h"

#ifndef PROT_NONE
#define PROT_NONE 0
#define PROT_READ 1
#define PROT_WRITE 2
#define PROT_EXEC 4
#define MAP_SHARED 1
#define MAP_PRIVATE 2
#define MAP_FIXED 0x10
#define MAP_ANON 0x20
#define MAP_ANONYMOUS MAP_ANON
#define MAP_FAILED reinterpret_cast<void *>(~uintptr_t{0})
#endif
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0x4000
#endif
namespace host_memory::win32 {
long page_size();
// SEC_RESERVE: charged as views are committed (a view mapped anywhere is, unless MAP_NORESERVE).
i32 create_backing(uint64_t bytes);
// Committed whole, charged at creation: views at fixed addresses need nothing more.
i32 create_committed_backing(uint64_t bytes);
void close_backing(i32 id);
// map(nullptr, n, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0): a reservation, a placeholder.
// map(nullptr, n, prot, MAP_SHARED, id, offset): a view anywhere.
// map(at, n, prot, MAP_FIXED | MAP_SHARED, id, offset): a view in place of the placeholder there.
// map(at, n, PROT_NONE, MAP_FIXED | MAP_ANON | MAP_PRIVATE, -1, 0): the view based at `at` leaves,
// its addresses a placeholder again. Windows takes a view out whole: `at` must be a view's base.
void *map(void *address, size_t bytes, i32 protection, i32 flags, i32 id, uint64_t offset);
i32 commit(void *address, size_t bytes);
void report_commit_failure(void *address, size_t bytes, i32 error);
i32 protect(void *address, size_t bytes, i32 protection);
// An allocation, a reservation or a view, given back whole from its base.
i32 unmap(void *address, size_t bytes);
// The placeholder calls exist (Windows 10).
bool placeholders();
// Fixed views: how many were retried after merging the placeholders round them, and how many failed
// after that retry.
struct placeholder_counters { uint64_t retries, failures; };
placeholder_counters placeholder_stats();
}
