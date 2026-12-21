#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "whp_heap_memory.h"
#include "whp_runtime.h"
#include "helpers/console_diagnostics.h"
#include "mimalloc.h"
#include "mimalloc/types.h"
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>

extern "C" bool whp_visit_allocator_metadata(bool (*)(void *, size_t));
extern "C" bool whp_manage_allocator_arena(void *, size_t);
extern "C" size_t whp_release_allocator_arena(void);
extern "C" size_t whp_purge_held_segments(void);
extern "C" void whp_allocator_arena_use(size_t *, size_t *, size_t *, size_t *, uint32_t *);
namespace whp::heap_memory {
namespace {
void *arena{};
size_t arena_bytes{};
bool visit(void *p, size_t bytes) { return add_object(p, bytes); }
void output(const char *message, void *) { if (message) std::fputs(message, stderr); }
int report_out_of_memory(void *) {
    const arena_use now = use();
    MEMORYSTATUSEX system{};
    system.dwLength = sizeof(system);
    GlobalMemoryStatusEx(&system);
    static char line[512];
    std::snprintf(line, sizeof(line),
                  "[whp-heap] out of memory: the heap arena's %zu blocks of %zu MiB are %zu claimed (%zu by segments of "
                  "threads that ended), %zu of its %zu MiB committed; the system has %llu of %llu MiB of commit left; "
                  "the last commit in the arena failed with Windows error %lu\n",
                  now.blocks, now.block_bytes >> 20, now.claimed, now.abandoned, now.committed >> 20, now.reserved >> 20,
                  static_cast<unsigned long long>(system.ullAvailPageFile >> 20),
                  static_cast<unsigned long long>(system.ullTotalPageFile >> 20), now.last_commit_error);
    std::fputs(line, stderr);
    std::fflush(stderr);
    return 0;
}
// Said once, without allocating: the heap has nothing left to give. Resident code cannot call Windows (a system call
// in the VM is an invalid opcode), so the report is made outside the VM.
void out_of_memory(int error, void *) {
    static std::atomic<bool> said{false};
    if (error != ENOMEM || said.exchange(true)) return;
    run_on_host(&report_out_of_memory, nullptr);
}
}

arena_use use() {
    arena_use out{};
    if (!arena) return out;
    uint32_t commit_error = 0;
    whp_allocator_arena_use(&out.blocks, &out.claimed, &out.block_bytes, &out.abandoned, &commit_error);
    out.last_commit_error = commit_error;
    out.reserved = arena_bytes;
    MEMORY_BASIC_INFORMATION info{};
    for (uintptr_t at = reinterpret_cast<uintptr_t>(arena), end = at + arena_bytes; at < end;) {
        if (!VirtualQuery(reinterpret_cast<void *>(at), &info, sizeof(info))) break;
        const uintptr_t next = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
        if (next <= at) break;
        if (info.State == MEM_COMMIT) out.committed += (next < end ? next : end) - at;
        at = next;
    }
    return out;
}

bool initialize(size_t capacity) {
    if (arena) return true;
    constexpr size_t padding = 32ull << 20;
    if (!capacity || capacity > (8ull << 30)) return false;
    mi_collect(true);
    mi_register_output(&output, nullptr);
    mi_register_error(&out_of_memory, nullptr);
    mi_option_enable(mi_option_show_errors);
    void *memory = VirtualAlloc(nullptr, capacity + padding, MEM_RESERVE, PAGE_READWRITE);
    if (!memory || !add_lazy_region(memory, capacity + padding, false)) {
        std::fprintf(stderr, "[whp-heap] cannot reserve the %zu-byte arena (Windows error %lu)\n", capacity + padding,
                     static_cast<unsigned long>(GetLastError()));
        if (memory) VirtualFree(memory, 0, MEM_RELEASE);
        return false;
    }
    if (!whp_manage_allocator_arena(memory, capacity + padding)) {
        VirtualFree(memory, 0, MEM_RELEASE);
        return false;
    }
    mi_option_set(mi_option_arena_reserve, 0);
    mi_option_set(mi_option_disallow_os_alloc, 1);
    mi_option_set(mi_option_purge_delay, -1);
    mi_option_set(mi_option_destroy_on_exit, 0);
    arena = memory;
    arena_bytes = capacity + padding;
    if (console_diagnostics) std::fprintf(stderr, "[whp-heap] stable arena %p + %zu bytes (reserved)\n", arena, arena_bytes);
    return true;
}

size_t release_free() {
    if (!arena || whp::initialized()) return 0;
    mi_collect(true);
    const size_t purged = whp_purge_held_segments();
    const size_t released = whp_release_allocator_arena();
    if (console_diagnostics)
        std::fprintf(stderr, "[whp-heap] %zu MiB decommitted, %zu MiB of it free spans in held segments\n",
                     (released + purged) >> 20, purged >> 20);
    return released;
}

bool register_allocations() {
    if (!arena || !add_memory(arena, arena_bytes, true)) return false;
    uintptr_t current = 0;
    MEMORY_BASIC_INFORMATION info{};
    size_t spans = 0;
    while (VirtualQuery(reinterpret_cast<void *>(current), &info, sizeof(info))) {
        const auto next = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
        if (next <= current) return false;
        const bool in_arena = current - reinterpret_cast<uintptr_t>(arena) < arena_bytes;
        if (!in_arena && info.State == MEM_COMMIT && info.Type == MEM_PRIVATE &&
            !(info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
            mi_is_in_heap_region(reinterpret_cast<void *>(current + 1))) {
            auto *segment = reinterpret_cast<mi_segment_t *>(current & ~uintptr_t{MI_SEGMENT_SIZE - 1});
            if (segment->memid.memkind != MI_MEM_ARENA) segment->dont_free = true;
            if (!add_memory_uncovered(reinterpret_cast<void *>(current), info.RegionSize, true)) return false;
            ++spans;
        }
        current = next;
    }
    if (console_diagnostics) std::fprintf(stderr, "[whp-heap] registered %zu allocator spans\n", spans);
    for (auto *heap : {mi_heap_get_default(), mi_heap_get_backing()}) {
        if (!heap || !heap->tld || !add_object(heap, sizeof(*heap)) ||
            !add_object(heap->tld, sizeof(*heap->tld))) return false;
    }
    return whp_visit_allocator_metadata(&visit);
}
}
