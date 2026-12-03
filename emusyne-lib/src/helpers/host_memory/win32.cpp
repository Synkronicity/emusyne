#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "win32.h"
#include <array>
#include <cerrno>
#include <cstdio>

#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif
#ifndef MEM_COALESCE_PLACEHOLDERS
#define MEM_COALESCE_PLACEHOLDERS 0x00000001
#endif

namespace host_memory::win32 {
namespace {
std::array<HANDLE, 16> sections{};

// VirtualAlloc2, MapViewOfFile3 and UnmapViewOfFileEx are kernelbase.dll's, Windows 10 on.
using virtual_alloc2 = PVOID(WINAPI *)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, PVOID, ULONG);
using map_view_of_file3 = PVOID(WINAPI *)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, PVOID, ULONG);
using unmap_view_of_file_ex = BOOL(WINAPI *)(PVOID, ULONG);
struct placeholder_calls {
    virtual_alloc2 reserve{};
    map_view_of_file3 map{};
    unmap_view_of_file_ex unmap{};
};

const placeholder_calls &calls() {
    static const placeholder_calls found = [] {
        placeholder_calls c{};
        HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll");
        if (!kernelbase) kernelbase = LoadLibraryW(L"kernelbase.dll");
        if (!kernelbase) return c;
        c.reserve = reinterpret_cast<virtual_alloc2>(reinterpret_cast<void *>(GetProcAddress(kernelbase, "VirtualAlloc2")));
        c.map = reinterpret_cast<map_view_of_file3>(reinterpret_cast<void *>(GetProcAddress(kernelbase, "MapViewOfFile3")));
        c.unmap = reinterpret_cast<unmap_view_of_file_ex>(reinterpret_cast<void *>(GetProcAddress(kernelbase, "UnmapViewOfFileEx")));
        return c;
    }();
    return found;
}

placeholder_counters counters{};
DWORD protection(i32 prot) {
    if (prot == PROT_NONE) return PAGE_NOACCESS;
    if (prot == PROT_READ) return PAGE_READONLY;
    if (prot == (PROT_READ | PROT_WRITE)) return PAGE_READWRITE;
    return 0;
}
}

long page_size() { SYSTEM_INFO info; GetSystemInfo(&info); return static_cast<long>(info.dwPageSize); }

namespace {
i32 create_section(uint64_t bytes, DWORD kind) {
    if (!bytes) return -1;
    for (size_t i = 0; i != sections.size(); ++i) {
        if (sections[i]) continue;
        sections[i] = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | kind,
                                         DWORD(bytes >> 32), DWORD(bytes), nullptr);
        if (!sections[i]) return -1;
        return static_cast<i32>(i);
    }
    errno = EMFILE;
    return -1;
}

// A view at `address` in place of the placeholder there, or the view based there out again.
void *map_fixed(void *address, size_t bytes, i32 prot, i32 flags, i32 id, uint64_t offset) {
    const placeholder_calls &c = calls();
    if (!c.reserve || !c.map || !c.unmap) { errno = ENOTSUP; return MAP_FAILED; }
    if (id < 0) {
        if (prot != PROT_NONE || !(flags & MAP_ANON) || offset) { errno = EINVAL; return MAP_FAILED; }
        if (!c.unmap(address, MEM_PRESERVE_PLACEHOLDER)) { errno = EINVAL; return MAP_FAILED; }
        return address;
    }
    const DWORD p = protection(prot);
    if (prot == PROT_NONE || !p || static_cast<size_t>(id) >= sections.size() || !sections[id] ||
        !(flags & MAP_SHARED)) {
        errno = EINVAL; return MAP_FAILED;
    }
    // The placeholder split to exactly this range: refused, harmlessly, where it is that range already.
    VirtualFree(address, bytes, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
    if (c.map(sections[id], GetCurrentProcess(), address, offset, bytes, MEM_REPLACE_PLACEHOLDER, p, nullptr, 0))
        return address;
    // The range straddled placeholders: they merge, split again, and the view maps once more.
    counters.retries++;
    VirtualFree(address, bytes, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
    VirtualFree(address, bytes, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
    if (c.map(sections[id], GetCurrentProcess(), address, offset, bytes, MEM_REPLACE_PLACEHOLDER, p, nullptr, 0))
        return address;
    counters.failures++;
    errno = ENOMEM;
    return MAP_FAILED;
}
}

// SEC_RESERVE: committed whole, charged the system's commit limit before anything ran.
i32 create_backing(uint64_t bytes) { return create_section(bytes, SEC_RESERVE); }

i32 create_committed_backing(uint64_t bytes) { return create_section(bytes, SEC_COMMIT); }

void close_backing(i32 id) {
    if (id < 0 || static_cast<size_t>(id) >= sections.size() || !sections[id]) return;
    CloseHandle(sections[id]); sections[id] = nullptr;
}

void *map(void *address, size_t bytes, i32 prot, i32 flags, i32 id, uint64_t offset) {
    if (bytes && (flags & MAP_FIXED)) return map_fixed(address, bytes, prot, flags, id, offset);
    if (!bytes || address) { errno = ENOTSUP; return MAP_FAILED; }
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
        // A reservation is a placeholder, which fixed views can replace.
        result = prot == PROT_NONE && calls().reserve
            ? calls().reserve(nullptr, nullptr, bytes, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0)
            : VirtualAlloc(nullptr, bytes, MEM_RESERVE | (prot == PROT_NONE ? 0 : MEM_COMMIT), p);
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

bool placeholders() {
    const placeholder_calls &c = calls();
    return c.reserve && c.map && c.unmap;
}

placeholder_counters placeholder_stats() { return counters; }
}
