#pragma once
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
namespace X86::host_mmu::win32 {
long page_size();
i32 create_backing(uint64_t bytes);
void close_backing(i32 id);
void *map(void *address, size_t bytes, i32 protection, i32 flags, i32 id, uint64_t offset);
i32 commit(void *address, size_t bytes);
void report_commit_failure(void *address, size_t bytes, i32 error);
i32 protect(void *address, size_t bytes, i32 protection);
i32 unmap(void *address, size_t bytes);
}
