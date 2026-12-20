#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <cstddef>
#include "mimalloc.h"
#include <cstring>
#include "whp_imports.h"
extern "C" {
static void (*host_free)(void *);
static void *(*host_realloc)(void *, size_t);
static void (*host_aligned_free)(void *);
static void resolve_host() {
    HMODULE crt = GetModuleHandleW(L"ucrtbase.dll");
    host_free = reinterpret_cast<decltype(host_free)>(GetProcAddress(crt, "free"));
    host_realloc = reinterpret_cast<decltype(host_realloc)>(GetProcAddress(crt, "realloc"));
    host_aligned_free = reinterpret_cast<decltype(host_aligned_free)>(GetProcAddress(crt, "_aligned_free"));
}

void *malloc(size_t bytes) { return mi_malloc(bytes); }
void *calloc(size_t count, size_t bytes) { return mi_calloc(count, bytes); }

void free(void *p) {
    if (!p || mi_is_in_heap_region(p)) mi_free(p);
    else { if (!host_free) resolve_host(); host_free(p); }
}

void *realloc(void *p, size_t bytes) {
    if (!p || mi_is_in_heap_region(p)) return mi_realloc(p, bytes);
    if (!host_realloc) resolve_host();
    return host_realloc(p, bytes);
}
}

// The CRT's own allocators that malloc's replacement does not reach: the import slots pointed at mimalloc, as the sync
// and time services point theirs. libc++abi allocates every exception object with _aligned_malloc (the 360's
// interpreter raises guest interrupts as exceptions), and libc++'s locale guard copies with _strdup; the CRT's would
// take the process heap, which the VM does not map. Blocks the CRT made before go back to it.
namespace {
void *resident_aligned_malloc(size_t bytes, size_t alignment) { return mi_malloc_aligned(bytes, alignment); }
void resident_aligned_free(void *p) {
    if (!p || mi_is_in_heap_region(p)) mi_free(p);
    else {
        if (!host_aligned_free) resolve_host();
        host_aligned_free(p);
    }
}
char *resident_strdup(const char *text) {
    const size_t bytes = std::strlen(text) + 1;
    auto *copy = static_cast<char *>(mi_malloc(bytes));
    if (copy) std::memcpy(copy, text, bytes);
    return copy;
}
}
namespace whp {
bool install_allocation_redirects() {
    return redirect_import("_aligned_malloc", reinterpret_cast<void *>(&resident_aligned_malloc)) &&
           redirect_import("_aligned_free", reinterpret_cast<void *>(&resident_aligned_free)) &&
           redirect_import("_strdup", reinterpret_cast<void *>(&resident_strdup));
}
}
