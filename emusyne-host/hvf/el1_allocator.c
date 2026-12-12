// The macOS EL1 build's mimalloc: its static.c, with each thread's metadata (its heap and TLD) taken
// from a pool in the executable's own data, which the VM maps from the start, as the Windows build's
// (whp_allocator.c). From the OS (mimalloc's own way), the heap of a thread started after the VM was
// made is memory the VM does not have: code running in the VM that frees one of that thread's blocks,
// the first free into a full page, writes the owning heap's delayed-free list there and faulted
// (2026-12-12: the 360's command processor freeing a set's node that a thread started with the render
// inspector had allocated). The free, left half done, also left the page's delayed-free flag set, and
// the owning thread, exiting, waited on it for ever.
#include <stdbool.h>
#include <stdio.h>
static void *el1_thread_data_zalloc(void);
static void el1_thread_data_free(void *);
#define MI_THREAD_DATA_ZALLOC() el1_thread_data_zalloc()
#define MI_THREAD_DATA_FREE(p) el1_thread_data_free(p)
#include "../../emusyne-lib/vendor/mimalloc/src/static.c"

// More threads than the emulator runs at once (its own, the drivers', the system's), each slot a few KB.
#define EL1_THREAD_SLOTS 1024
mi_decl_align(16384) static mi_thread_data_t el1_thread_data[EL1_THREAD_SLOTS];
static _Atomic(bool) el1_thread_used[EL1_THREAD_SLOTS];

static void *el1_thread_data_zalloc(void) {
    for (size_t n = 0; n < EL1_THREAD_SLOTS; ++n) {
        bool expected = false;
        if (mi_atomic_cas_strong_acq_rel(&el1_thread_used[n], &expected, true)) {
            _mi_memzero(&el1_thread_data[n], sizeof(mi_thread_data_t));
            return &el1_thread_data[n];
        }
    }
    // Every slot taken: from the OS, as mimalloc's own, said once (the VM may not have it).
    static _Atomic(bool) said;
    bool expected = false;
    if (mi_atomic_cas_strong_acq_rel(&said, &expected, true))
        fprintf(stderr, "[el1-heap] the thread metadata pool is full (%u live threads): a thread's heap from the OS, "
                        "outside the VM's memory\n", (unsigned)EL1_THREAD_SLOTS);
    mi_memid_t memid;
    mi_thread_data_t *td = (mi_thread_data_t *)_mi_os_zalloc(sizeof(mi_thread_data_t), &memid);
    if (td) td->memid = memid;
    return td;
}

static void el1_thread_data_free(void *p) {
    mi_thread_data_t *td = (mi_thread_data_t *)p;
    if (td >= el1_thread_data && td < el1_thread_data + EL1_THREAD_SLOTS) {
        mi_atomic_store_release(&el1_thread_used[td - el1_thread_data], false);
        return;
    }
    _mi_os_free(td, sizeof(mi_thread_data_t), td->memid);
}
