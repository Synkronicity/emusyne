#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "whp_runtime.h"
#include "mimalloc.h"
#include "mimalloc/types.h"
#include <cstdio>

namespace {
mi_heap_t *heap;
int payload(void *) {
    if (!whp::resident()) return 1;
    for (unsigned round = 0; round < 128; ++round) {
        const size_t size = (round + 1) * 513;
        auto *p = static_cast<volatile unsigned char *>(mi_heap_malloc(heap, size));
        if (!p) return 2;
        for (size_t i = 0; i != size; ++i) p[i] = static_cast<unsigned char>(i + round);
        for (size_t i = 0; i != size; ++i)
            if (p[i] != static_cast<unsigned char>(i + round)) return 3;
        mi_free(const_cast<unsigned char *>(p));
    }
    return 0;
}

bool add_export(const wchar_t *module_name, const char *name) {
    HMODULE module = GetModuleHandleW(module_name);
    if (!module) return false;
    const auto function = GetProcAddress(module, name);
    return function && whp::add_module(reinterpret_cast<void *>(function));
}
}

LONG WINAPI crash(EXCEPTION_POINTERS *p) {
    std::fprintf(stderr, "heap shutdown exception: code=%lx pc=%llx address=%llx\n",
        p->ExceptionRecord->ExceptionCode, p->ContextRecord->Rip,
        p->ExceptionRecord->NumberParameters > 1 ? p->ExceptionRecord->ExceptionInformation[1] : 0);
    return EXCEPTION_EXECUTE_HANDLER;
}

int main() {
    SetUnhandledExceptionFilter(crash);
    constexpr size_t bytes = (256ull + 32) << 20;
    void *arena = VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    mi_arena_id_t id{};
    if (!arena || !mi_manage_os_memory_ex(arena, bytes, true, false, true, -1, true, &id)) { std::fprintf(stderr, "arena setup failed\n"); return 1; }
    mi_option_set(mi_option_arena_reserve, 0);
    mi_option_set(mi_option_purge_delay, -1);
    mi_option_set(mi_option_destroy_on_exit, 0);
    heap = mi_heap_new_in_arena(id);
    if (!heap) { std::fprintf(stderr, "heap creation failed\n"); return 1; }
    mi_heap_t *previous_heap = mi_heap_set_default(heap);
    // Warm owner-thread allocator metadata and its random state before residency.
    mi_free(mi_heap_malloc(heap, 64));
    mi_option_set(mi_option_disallow_os_alloc, 1);
    std::fprintf(stderr, "heap pointers: exe=%p arena=%p heap=%p tld=%p backing=%p\n", GetModuleHandleW(nullptr), arena, heap, heap->tld, mi_heap_get_backing());
    // Heap descriptors occupy a live mimalloc segment whose free-span metadata is shared by this thread.
    auto *heap_segment = reinterpret_cast<mi_segment_t *>(reinterpret_cast<uintptr_t>(heap) & ~uintptr_t{MI_SEGMENT_SIZE - 1});
    const bool setup = whp::initialize() && whp::add_memory(arena, bytes, true) &&
        whp::add_object(heap_segment, sizeof(*heap_segment)) &&
        whp::add_object(heap, sizeof(*heap)) && whp::add_object(heap->tld, sizeof(*heap->tld)) &&
        whp::add_object(mi_heap_get_backing(), sizeof(*heap)) &&
        add_export(L"ucrtbase.dll", "memcpy") &&
        add_export(L"kernel32.dll", "QueryPerformanceCounter") &&
        whp::add_memory(reinterpret_cast<void *>(0x7ffe0000), 4096, false);
    const int result = setup ? whp::enter(payload, nullptr) : -1;
    std::fprintf(stderr, "WHP managed heap: setup=%u result=%d\n", setup, result);
    const bool stopped = whp::shutdown();
    // Restore the backing heap before mimalloc runs its process/FLS cleanup.
    mi_heap_set_default(previous_heap);
    if (stopped) mi_heap_delete(heap);
    // The allocator retains its arena registration for process lifetime.
    // Do not VirtualFree it while mimalloc can still reference that memory.
    const int exit_code = setup && result == 0 && stopped ? 0 : 1;
    std::fprintf(stderr, "WHP heap completion: stopped=%u exit=%d\n", stopped, exit_code);
    return exit_code;
}
