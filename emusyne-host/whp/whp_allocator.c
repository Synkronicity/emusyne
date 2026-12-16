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
size_t whp_release_memory(void *pointer, size_t bytes);
// While the arena is released between machines (whp_purge_held_segments), a decommit in it is real.
static bool whp_releasing;
// The last Windows error a commit in the arena failed with, for the out-of-memory report.
static volatile LONG whp_last_commit_error;
static LPVOID whp_virtual_alloc(LPVOID pointer, SIZE_T bytes, DWORD type, DWORD protect) {
    if (pointer && whp_arena_start) {
        if (type == MEM_RESET) return pointer;
        if (type == MEM_COMMIT) {
            const uint32_t error = whp_in_arena(pointer, bytes) ? whp_commit_memory(pointer, bytes)
                                                                : whp_commit_outside(pointer, bytes);
            if (!error) return pointer;
            InterlockedExchange(&whp_last_commit_error, (LONG)error);
            SetLastError(error);
            return NULL;
        }
    }
    return VirtualAlloc(pointer, bytes, type, protect);
}

static BOOL whp_virtual_free(LPVOID pointer, SIZE_T bytes, DWORD type) {
    if (type == MEM_DECOMMIT && whp_in_arena(pointer, bytes)) {
        if (whp_releasing) whp_release_memory(pointer, bytes);
        return TRUE;
    }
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

// The arena's blocks, those claimed (each holds one segment), the block size, segments their threads left behind, and
// the last commit error in the arena.
void whp_allocator_arena_use(size_t *blocks, size_t *claimed, size_t *block_bytes, size_t *abandoned, uint32_t *commit_error) {
    *blocks = *claimed = 0;
    *block_bytes = MI_ARENA_BLOCK_SIZE;
    for (size_t i = 0; i < mi_arena_get_count(); ++i) {
        mi_arena_t *arena = mi_arena_from_index(i);
        if (!arena || !arena->blocks_inuse || !whp_in_arena(arena->start, MI_ARENA_BLOCK_SIZE)) continue;
        *blocks += arena->block_count;
        for (size_t block = 0; block < arena->block_count; ++block)
            if (_mi_bitmap_is_claimed(arena->blocks_inuse, arena->field_count, 1, mi_bitmap_index_create_from_bit(block))) ++*claimed;
    }
    *abandoned = mi_atomic_load_relaxed(&_mi_subproc_from_id(mi_subproc_main())->abandoned_count);
    *commit_error = (uint32_t)whp_last_commit_error;
}

size_t whp_release_memory(void *pointer, size_t bytes);
static bool whp_claim_block(mi_arena_t *arena, size_t block) {
    return block < arena->block_count &&
           _mi_bitmap_try_claim(arena->blocks_inuse, arena->field_count, 1, mi_bitmap_index_create_from_bit(block));
}
static void whp_return_block(mi_arena_t *arena, size_t block) {
    const mi_bitmap_index_t index = mi_bitmap_index_create_from_bit(block);
    _mi_bitmap_unclaim(arena->blocks_committed, arena->field_count, 1, index);
    _mi_bitmap_unclaim(arena->blocks_purge, arena->field_count, 1, index);
    _mi_bitmap_unclaim(arena->blocks_inuse, arena->field_count, 1, index);
}
size_t whp_release_allocator_arena(void) {
    size_t released = 0;
    for (size_t i = 0; i < mi_arena_get_count(); ++i) {
        mi_arena_t *arena = mi_arena_from_index(i);
        if (!arena || !arena->blocks_committed || !arena->blocks_purge || !whp_in_arena(arena->start, MI_ARENA_BLOCK_SIZE))
            continue;
        bool held = false;
        for (size_t block = 0; block < arena->block_count; ++block) {
            if (!whp_claim_block(arena, block)) {
                if (held) whp_return_block(arena, block - 1);
                held = false;
                continue;
            }
            if (held) {
                released += whp_release_memory(mi_arena_block_start(arena, block - 1), 2 * MI_ARENA_BLOCK_SIZE);
                whp_return_block(arena, block - 1);
            } else released += whp_release_memory(mi_arena_block_start(arena, block), MI_ARENA_BLOCK_SIZE);
            held = true;
        }
        if (held) whp_return_block(arena, arena->block_count - 1);
    }
    return released;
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

// Between machines (the VM gone), the free spans of the segments this thread owns, and of abandoned ones, are decommitted.
// A machine's threads end with it; their segments come to this thread (mi_collect's reclaim), and a few blocks that
// outlive the machine keep each one, with all it ever committed: neither purges (purge_delay -1) nor decommits (above)
// happen while machines run, and the arena's release takes whole free blocks only. Each machine switch kept a few more
// such segments, ~65 MiB, until the arena was full and malloc failed (issue 79). Segments other threads own are theirs.
// This reads mimalloc's segments directly (mi_segment_t's slices, a free span's block_size 0, commit_mask,
// mi_segment_purge): a mimalloc update must recheck it.
size_t whp_purge_held_segments(void) {
    size_t before = 0, after = 0;
    const uintptr_t me = _mi_thread_id();
    // _mi_os_purge does nothing while purge_delay is negative, as the arena keeps it while machines run.
    const long delay = mi_option_get(mi_option_purge_delay);
    mi_option_set(mi_option_purge_delay, 0);
    whp_releasing = true;
    for (size_t i = 0; i < mi_arena_get_count(); ++i) {
        mi_arena_t *arena = mi_arena_from_index(i);
        if (!arena || !whp_in_arena(arena->start, MI_ARENA_BLOCK_SIZE)) continue;
        for (size_t block = 0; block < arena->block_count; ++block) {
            if (!_mi_bitmap_is_claimed(arena->blocks_inuse, arena->field_count, 1, mi_bitmap_index_create_from_bit(block))) continue;
            mi_segment_t *segment = (mi_segment_t *)mi_arena_block_start(arena, block);
            if (_mi_ptr_cookie(segment) != segment->cookie || segment->kind != MI_SEGMENT_NORMAL) continue;
            const uintptr_t owner = mi_atomic_load_relaxed(&segment->thread_id);
            if (owner != me && owner != 0) continue;
            before += _mi_commit_mask_committed_size(&segment->commit_mask, MI_SEGMENT_SIZE);
            const mi_slice_t *end = mi_segment_slices_end(segment);
            for (mi_slice_t *slice = &segment->slices[segment->segment_info_slices]; slice < end && slice->slice_count;
                 slice += slice->slice_count) {
                if (slice->block_size) continue;
                const size_t index = (size_t)(slice - segment->slices);
                const bool allow = segment->allow_purge;
                segment->allow_purge = true;
                mi_segment_purge(segment, (uint8_t *)segment + index * MI_SEGMENT_SLICE_SIZE, slice->slice_count * MI_SEGMENT_SLICE_SIZE);
                segment->allow_purge = allow;
            }
            after += _mi_commit_mask_committed_size(&segment->commit_mask, MI_SEGMENT_SIZE);
        }
    }
    whp_releasing = false;
    mi_option_set(mi_option_purge_delay, delay);
    return before - after;
}
