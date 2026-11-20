static void *whp_thread_data_zalloc(void);
static void whp_thread_data_free(void *);
#define MI_THREAD_DATA_ZALLOC() whp_thread_data_zalloc()
#define MI_THREAD_DATA_FREE(p) whp_thread_data_free(p)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdbool.h>
#include <stdint.h>
uint32_t whp_commit_memory(void *pointer, size_t bytes);
uint32_t whp_commit_host_memory(void *pointer, size_t bytes);
static uintptr_t whp_arena_start, whp_arena_end;
static bool whp_in_arena(const void *pointer, size_t bytes) {
    const uintptr_t p = (uintptr_t)pointer;
    return p >= whp_arena_start && p < whp_arena_end && bytes <= whp_arena_end - p;
}

static uint32_t whp_commit_outside(void *pointer, size_t bytes);
static LPVOID whp_virtual_alloc(LPVOID pointer, SIZE_T bytes, DWORD type, DWORD protect) {
    if (pointer && whp_arena_start) {
        if (type == MEM_RESET) return pointer;
        if (type == MEM_COMMIT) {
            const uint32_t error = whp_in_arena(pointer, bytes) ? whp_commit_memory(pointer, bytes)
                                                                : whp_commit_outside(pointer, bytes);
            if (!error) return pointer;
            SetLastError(error);
            return NULL;
        }
    }
    return VirtualAlloc(pointer, bytes, type, protect);
}

static BOOL whp_virtual_free(LPVOID pointer, SIZE_T bytes, DWORD type) {
    if (type == MEM_DECOMMIT && whp_in_arena(pointer, bytes)) return TRUE;
    return VirtualFree(pointer, bytes, type);
}
#define VirtualAlloc whp_virtual_alloc
#define VirtualFree whp_virtual_free
#include "../../emusyne-lib/vendor/mimalloc/src/static.c"
#undef VirtualAlloc
#undef VirtualFree

static uint32_t whp_commit_outside(void *pointer, size_t bytes) {
    const uintptr_t p = (uintptr_t)pointer;
    if (p % MI_SEGMENT_SIZE && mi_is_in_heap_region(pointer)) {
        mi_segment_t *segment = _mi_ptr_segment(pointer);
        const uintptr_t start = (uintptr_t)segment;
        if (_mi_ptr_cookie(segment) == segment->cookie && segment->kind == MI_SEGMENT_NORMAL &&
            bytes <= segment->segment_size - (p - start))
            return whp_commit_host_memory(segment, segment->segment_size);
    }
    return whp_commit_host_memory(pointer, bytes);
}

#define WHP_THREAD_SLOTS 1024
mi_decl_align(4096) static mi_thread_data_t whp_thread_data[WHP_THREAD_SLOTS];
static _Atomic(bool) whp_thread_used[WHP_THREAD_SLOTS];
static void *whp_thread_data_zalloc(void) {
    for (size_t n = 0; n < WHP_THREAD_SLOTS; ++n) {
        bool expected = false;
        if (mi_atomic_cas_strong_acq_rel(&whp_thread_used[n], &expected, true)) {
            _mi_memzero(&whp_thread_data[n], sizeof(mi_thread_data_t));
            return &whp_thread_data[n];
        }
    }
    _mi_error_message(ENOMEM, "WHP thread metadata pool exhausted (%u live heaps)\n", WHP_THREAD_SLOTS);
    return NULL;
}

static void whp_thread_data_free(void *p) {
    const size_t n = (mi_thread_data_t *)p - whp_thread_data;
    mi_assert_internal(n < WHP_THREAD_SLOTS);
    mi_atomic_store_release(&whp_thread_used[n], false);
}

bool whp_manage_allocator_arena(void *start, size_t size) {
    mi_memid_t memid = _mi_memid_create(MI_MEM_EXTERNAL);
    memid.initially_committed = false;
    memid.initially_zero = true;
    memid.is_pinned = false;
    for (size_t i = 0; i < mi_arena_get_count(); ++i) {
        mi_arena_t *arena = mi_arena_from_index(i);
        if (arena) arena->exclusive = true;
    }
    whp_arena_start = (uintptr_t)start;
    whp_arena_end = (uintptr_t)start + size;
    return mi_manage_os_memory_ex2(start, size, false, -1, false, memid, NULL);
}

typedef bool (*whp_memory_visitor)(void *, size_t);
bool whp_visit_allocator_metadata(whp_memory_visitor visit) {
    for (size_t i = 0; i < mi_arena_get_count(); ++i) {
        mi_arena_t *arena = mi_arena_from_index(i);
        if (arena && !visit(arena, arena->meta_size)) return false;
    }
    for (size_t i = 0; i < MI_SEGMENT_MAP_MAX_PARTS; ++i) {
        mi_segmap_part_t *part = mi_atomic_load_ptr_relaxed(mi_segmap_part_t, &mi_segment_map[i]);
        if (part && !visit(part, sizeof(*part))) return false;
    }
    return true;
}
