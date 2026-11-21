#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "win32.h"
#include <array>
#include <cerrno>
#include <cstdio>

namespace X86::host_mmu::win32 {
namespace {
std::array<HANDLE, 16> sections{};
DWORD protection(i32 prot) {
    if (prot == PROT_NONE) return PAGE_NOACCESS;
    if (prot == PROT_READ) return PAGE_READONLY;
    if (prot == (PROT_READ | PROT_WRITE)) return PAGE_READWRITE;
    return 0;
}
}

long page_size() { SYSTEM_INFO info; GetSystemInfo(&info); return static_cast<long>(info.dwPageSize); }

i32 create_backing(uint64_t bytes) {
    if (!bytes) return -1;
    for (size_t i = 0; i != sections.size(); ++i) {
        if (sections[i]) continue;
        // SEC_RESERVE: committed whole, charged the system's commit limit before anything ran.
        sections[i] = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
                                         DWORD(bytes >> 32), DWORD(bytes), nullptr);
        if (!sections[i]) return -1;
        return static_cast<i32>(i);
    }
    errno = EMFILE;
    return -1;
}

void close_backing(i32 id) {
    if (id < 0 || static_cast<size_t>(id) >= sections.size() || !sections[id]) return;
    CloseHandle(sections[id]); sections[id] = nullptr;
}

void *map(void *address, size_t bytes, i32 prot, i32 flags, i32 id, uint64_t offset) {
    if (!bytes || address || (flags & MAP_FIXED)) { errno = ENOTSUP; return MAP_FAILED; }
    void *result{};
    if (id >= 0) {
        if (static_cast<size_t>(id) >= sections.size() || !sections[id] ||
            (flags & ~MAP_NORESERVE) != MAP_SHARED || prot != (PROT_READ | PROT_WRITE)) {
            errno = EINVAL; return MAP_FAILED;
        }
        result = MapViewOfFile(sections[id], FILE_MAP_READ | FILE_MAP_WRITE,
                                DWORD(offset >> 32), DWORD(offset), bytes);
        if (result && !(flags & MAP_NORESERVE))
            if (const i32 error = commit(result, bytes)) {
                report_commit_failure(result, bytes, error);
                UnmapViewOfFile(result);
                errno = ENOMEM; return MAP_FAILED;
            }
    } else {
        const DWORD p = protection(prot);
        if (!p || !(flags & MAP_ANON) || offset) { errno = EINVAL; return MAP_FAILED; }
        result = VirtualAlloc(nullptr, bytes, MEM_RESERVE | (prot == PROT_NONE ? 0 : MEM_COMMIT), p);
    }
    if (!result) { errno = ENOMEM; return MAP_FAILED; }
    return result;
}

i32 commit(void *address, size_t bytes) {
    if (VirtualAlloc(address, bytes, MEM_COMMIT, PAGE_READWRITE)) return 0;
    const DWORD error = GetLastError();
    return error ? static_cast<i32>(error) : ERROR_NOT_ENOUGH_MEMORY;
}

void report_commit_failure(void *address, size_t bytes, i32 error) {
    std::fprintf(stderr, "[pc-hostmmu] cannot commit %zu bytes at %p (Windows error %d%s)\n", bytes,
                 address, error, error == ERROR_COMMITMENT_LIMIT ? ": the system's commit limit" : "");
}

i32 protect(void *address, size_t bytes, i32 prot) {
    const auto p = protection(prot); DWORD previous{};
    if (!p || !VirtualProtect(address, bytes, p, &previous)) { errno = EINVAL; return -1; }
    return 0;
}

i32 unmap(void *address, size_t) {
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(address, &info, sizeof(info)) || info.AllocationBase != address) {
        errno = EINVAL; return -1;
    }
    const bool released = info.Type == MEM_MAPPED ? UnmapViewOfFile(address) != 0
                                                  : VirtualFree(address, 0, MEM_RELEASE) != 0;
    if (!released) errno = EINVAL;
    return released ? 0 : -1;
}
}
