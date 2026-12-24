#include "el1_heap_memory.h"
#include "el1_identity_memory.h"
#if defined(__APPLE__) && defined(__aarch64__)
#include "mimalloc.h"
#include "mimalloc/types.h"
#include <sys/mman.h>
#include <cstdio>

namespace el1::heap_memory {
namespace {
constexpr size_t capacity = 8ull << 30;
// Vendored mimalloc uses 32MiB segments. Its public manage API trims an unaligned beginning.
constexpr size_t padding = 32ull << 20;
constexpr uint64_t preferred = 0xD0ull << 32;
uintptr_t base{};
size_t bytes{};
}

bool initialize() {
    if (base) return true;
    mi_collect(true);
    if (!register_current_allocations()) return false;
    void *memory = identity_memory::reserve(capacity + padding, preferred);
    if (!memory) {
        std::fprintf(stderr, "[el1-heap] cannot reserve the stable heap inside the identity range\n");
        return false;
    }
    const auto address = reinterpret_cast<uintptr_t>(memory);
    mi_arena_id_t arena{};
    if (!mi_manage_os_memory_ex(memory, capacity + padding, true, false, true,
                                -1, false, &arena)) {
        munmap(memory, capacity + padding);
        return false;
    }
    mi_option_set(mi_option_show_errors, 1);
    // disallow_os_alloc alone is NOT sufficient: mimalloc attempts automatic
    // arena reservation before consulting it.
    mi_option_set(mi_option_arena_reserve, 0);
    mi_option_set(mi_option_disallow_os_alloc, 1);
    mi_option_set(mi_option_disallow_arena_alloc, 0);
    mi_option_set(mi_option_purge_delay, -1);
    mi_option_set(mi_option_destroy_on_exit, 0);
    if (!identity_memory::add(memory, capacity + padding)) return false;
    base = address;
    bytes = capacity + padding;
    std::fprintf(stderr, "[el1-heap] owned ordinary-RW arena %p + %zu bytes; no automatic arena/OS growth or purge\n",
                 memory, bytes);
    return true;
}

bool register_current_allocations() {
    // The current thread's heap and TLD: mimalloc's main ones are statics; a later thread's are in
    // el1_allocator.c's pool (the executable's data), which the VM has from the start.
    for (mi_heap_t *heap : {mi_heap_get_default(), mi_heap_get_backing()}) {
        if (!heap || !heap->tld ||
            !identity_memory::add(heap, sizeof(*heap)) ||
            !identity_memory::add(heap->tld, sizeof(*heap->tld))) return false;
    }
    // So is the segment map, which every ownership query of a pointer outside the arenas reads;
    // libmalloc's free asks each zone about a pointer it was given.
    bool parts = true;
    mi_segment_map_visit_parts([](const void *part, size_t bytes, void *ok) {
        *static_cast<bool *>(ok) &= identity_memory::add(const_cast<void *>(part), bytes);
    }, &parts);
    if (!parts) return false;
    // The allocator's OS tag 100 collides with macOS's IOACCELERATOR tag.
    return identity_memory::capture_allocator(&mi_is_in_heap_region);
}

bool allocator_owns(uintptr_t address) { return mi_is_in_heap_region(reinterpret_cast<const void *>(address)); }

bool contains(uintptr_t address, size_t length) {
    return base && length && address >= base && length <= bytes && address - base <= bytes - length;
}

size_t capacity_bytes() { return capacity; }
}
#else
namespace el1::heap_memory {
bool initialize() { return false; }
bool register_current_allocations() { return false; }
bool contains(uintptr_t, size_t) { return false; }
bool allocator_owns(uintptr_t) { return false; }
size_t capacity_bytes() { return 0; }
}
#endif
