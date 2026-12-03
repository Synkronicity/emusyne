// Code memory: the process host's (executable pages of the process, as MIR's default allocator makes
// them: vendor/mir/mir-code-alloc-default.c, which is static to mir.c), and code put through any host's.
#include "code_memory.h"
#include "process_host.h"
#include "vendor/mir/mir-code-alloc.h"
#include <cstring>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#if defined(__APPLE__) && defined(__aarch64__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif
#endif

namespace host_memory {
namespace {
#if defined(_WIN32)
void *map(size_t bytes, void *) { return VirtualAlloc(nullptr, bytes, MEM_COMMIT, PAGE_EXECUTE); }
int unmap(void *address, size_t, void *) { return VirtualFree(address, 0, MEM_RELEASE) ? 0 : -1; }
int protect(void *address, size_t bytes, MIR_mem_protect_t prot, void *) {
    DWORD previous{};
    const DWORD to = prot == PROT_WRITE_EXEC ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ;
    if (!VirtualProtect(address, bytes, to, &previous)) return -1;
    if (prot == PROT_READ_EXEC) FlushInstructionCache(GetCurrentProcess(), address, bytes);
    return 0;
}
#else
void *map(size_t bytes, void *) {
#if defined(__APPLE__) && defined(__aarch64__)
    void *at = mmap(nullptr, bytes, PROT_EXEC | PROT_WRITE | PROT_READ, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
#else
    void *at = mmap(nullptr, bytes, PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
#endif
    return at == reinterpret_cast<void *>(-1) ? nullptr : at;
}
int unmap(void *address, size_t bytes, void *) { return munmap(address, bytes); }
int protect(void *address, size_t bytes, MIR_mem_protect_t prot, void *) {
#if defined(__APPLE__) && defined(__aarch64__)
    // MAP_JIT pages: this thread's view toggles between writable and executable.
    if (pthread_jit_write_protect_supported_np()) pthread_jit_write_protect_np(prot == PROT_READ_EXEC);
    if (prot == PROT_READ_EXEC) sys_icache_invalidate(address, bytes);
    return 0;
#else
    const int to = prot == PROT_WRITE_EXEC ? (PROT_READ | PROT_WRITE | PROT_EXEC) : (PROT_READ | PROT_EXEC);
    // mprotect takes whole pages: from the page the code starts in.
    const auto page = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
    const uintptr_t start = reinterpret_cast<uintptr_t>(address) & ~(page - 1);
    if (mprotect(reinterpret_cast<void *>(start), reinterpret_cast<uintptr_t>(address) + bytes - start, to)) return -1;
    if (prot == PROT_READ_EXEC)
        __builtin___clear_cache(static_cast<char *>(address), static_cast<char *>(address) + bytes);
    return 0;
#endif
}
#endif
MIR_code_alloc allocator{&map, &unmap, &protect, nullptr, nullptr};
} // namespace

MIR_code_alloc *process_code_memory() { return &allocator; }

void *map_code(MIR_code_alloc *code, size_t bytes) { return code ? MIR_mem_map(code, bytes) : nullptr; }

bool write_code(MIR_code_alloc *code, void *at, const void *bytes, size_t count) {
    if (!code || !at) return false;
    if (code->mem_write_data) return code->mem_write_data(at, bytes, count, code->user_data) == 0 &&
                                     MIR_mem_protect(code, at, count, PROT_READ_EXEC) == 0;
    if (MIR_mem_protect(code, at, count, PROT_WRITE_EXEC)) return false;
    std::memcpy(at, bytes, count);
    return MIR_mem_protect(code, at, count, PROT_READ_EXEC) == 0;
}
} // namespace host_memory
