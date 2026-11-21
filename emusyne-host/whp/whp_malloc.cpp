#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <cstddef>
#include "mimalloc.h"
extern "C" {
static void (*host_free)(void *);
static void *(*host_realloc)(void *, size_t);
static void resolve_host() {
    HMODULE crt = GetModuleHandleW(L"ucrtbase.dll");
    host_free = reinterpret_cast<decltype(host_free)>(GetProcAddress(crt, "free"));
    host_realloc = reinterpret_cast<decltype(host_realloc)>(GetProcAddress(crt, "realloc"));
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
