#include "el1_code_memory.h"
#include "el1_identity_memory.h"
#if defined(__APPLE__) && defined(__aarch64__)
#include "mir-code-alloc.h"
#undef MAP_FAILED
#include <sys/mman.h>
#include <unistd.h>
#include <libkern/OSCacheControl.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace el1::code_memory {
namespace {
constexpr size_t minimum_page = 4096;
constexpr uint64_t preferred = 0xE0ull << 32;
std::array<uint64_t, capacity / minimum_page / 64> used{};
std::mutex mutex;
uintptr_t base{};
size_t granule{}, live{};
size_t first_free{};
bool occupied(size_t page) { return (used[page / 64] >> (page % 64)) & 1; }

template<class Fn> bool each_word(size_t first, size_t count, Fn &&fn) {
    for (size_t p = first, end = first + count; p < end;) {
        const size_t bit = p % 64, take = std::min<size_t>(64 - bit, end - p);
        const uint64_t mask = (take == 64 ? ~uint64_t{0} : (uint64_t{1} << take) - 1) << bit;
        if (!fn(p / 64, mask)) return false;
        p += take;
    }
    return true;
}

void mark(size_t first, size_t count, bool value) {
    each_word(first, count, [value](size_t w, uint64_t mask) {
        used[w] = value ? used[w] | mask : used[w] & ~mask;
        return true;
    });
}

bool all_used(size_t first, size_t count) {
    return each_word(first, count, [](size_t w, uint64_t mask) { return (used[w] & mask) == mask; });
}

void *map(size_t bytes, void *) {
    std::lock_guard lock(mutex);
    if (!base || !bytes || bytes > capacity || bytes % granule) return MAP_FAILED;
    const size_t needed = bytes / granule, total = capacity / granule;
    size_t run = 0;
    for (size_t p = first_free; p < total;) {
        const uint64_t word = used[p / 64];
        if (!(p % 64) && (word == ~uint64_t{0} || (!word && needed - run >= 64))) {
            run = word ? 0 : run + 64;
            p += 64;
        } else {
            run = occupied(p) ? 0 : run + 1;
            p++;
        }
        if (run != needed) continue;
        const size_t first = p - needed;
        mark(first, needed, true);
        if (first == first_free) first_free = p;
        live += bytes;
        return reinterpret_cast<void *>(base + first * granule);
    }
    std::fprintf(stderr, "[el1-code] stable code pool exhausted: live=%zu request=%zu capacity=%zu\n",
                 live, bytes, capacity);
    return MAP_FAILED;
}

int unmap(void *pointer, size_t bytes, void *) {
    const auto address = reinterpret_cast<uintptr_t>(pointer);
    std::lock_guard lock(mutex);
    if (!contains(address, bytes) || (((address - base) | bytes) & (granule - 1))) return -1;
    const size_t first = (address - base) / granule, count = bytes / granule;
    if (!all_used(first, count)) return -1;
    mark(first, count, false);
    if (first < first_free) first_free = first;
    live -= bytes;
    return 0;
}

int protect(void *pointer, size_t bytes, MIR_mem_protect_t protection, void *) {
    if (!contains(reinterpret_cast<uintptr_t>(pointer), bytes)) return -1;
    if (protection != PROT_WRITE_EXEC && protection != PROT_READ_EXEC) return -1;
    if (protection == PROT_READ_EXEC) sys_icache_invalidate(pointer, bytes);
    return 0;
}

// Data kept beside code (a thunk's prefix): written where it lies, the pool being ordinary memory. No instruction changes,
// so the instruction cache is told nothing; code goes by protect, which tells it of the bytes it is given.
int write_data(void *pointer, const void *data, size_t bytes, void *) {
    if (!data || !contains(reinterpret_cast<uintptr_t>(pointer), bytes)) return -1;
    std::memcpy(pointer, data, bytes);
    return 0;
}

MIR_code_alloc callbacks{map, unmap, protect, nullptr, write_data};
}

bool initialize() {
    std::lock_guard lock(mutex);
    if (base) return true;
    granule = static_cast<size_t>(getpagesize());
    if (granule < minimum_page || (granule & (granule - 1))) return false;
    void *p = identity_memory::reserve(capacity, preferred);
    if (!p || !identity_memory::add(p, capacity)) return false;
    base = reinterpret_cast<uintptr_t>(p);
    std::fprintf(stderr, "[el1-code] stable ordinary-RW pool %p + %zu bytes; no MAP_JIT/host EXEC\n", p, capacity);
    return true;
}

MIR_code_alloc *allocator() { return &callbacks; }

bool contains(uintptr_t address, size_t bytes) {
    return base && bytes && address >= base && bytes <= capacity && address - base <= capacity - bytes;
}

uintptr_t boundary_after(uintptr_t address, uintptr_t limit) {
    if (base && address < base && base < limit) return base;
    if (base && address < base + capacity && base + capacity < limit) return base + capacity;
    return limit;
}

size_t allocated_bytes() { std::lock_guard lock(mutex); return live; }
}
#endif
