#include "kvm_code_memory.h"
#include "kvm_runtime.h"
#include "mir-code-alloc.h"
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <sys/mman.h>
#include <x86intrin.h>

namespace kvm::code_memory {
namespace {
constexpr size_t maximum_capacity = 4ull << 30, granule = 4096;
std::array<uint64_t, maximum_capacity / granule / 64> used{};
std::atomic_flag lock = ATOMIC_FLAG_INIT;
uintptr_t base{};
size_t capacity{}, live{}, search_page{};
uint64_t vm{};
struct guard {
    guard() { while (lock.test_and_set(std::memory_order_acquire)) _mm_pause(); }
    ~guard() { lock.clear(std::memory_order_release); }
};
bool occupied(size_t page) { return (used[page / 64] >> (page % 64)) & 1; }

void mark(size_t page, bool value) {
    if (value) used[page / 64] |= uint64_t{1} << (page % 64);
    else used[page / 64] &= ~(uint64_t{1} << (page % 64));
}

void *claim(size_t bytes) {
    guard held;
    if (!base || !bytes || bytes > capacity || bytes % granule) {
        std::fprintf(stderr, "[kvm-code] invalid allocation bytes=%zu live=%zu capacity=%zu\n", bytes, live, capacity);
        return nullptr;
    }
    const size_t needed = bytes / granule, total = capacity / granule;
    const size_t start = search_page;
    for (unsigned scan = 0; scan < (start ? 2u : 1u); ++scan) {
        size_t run = 0;
        for (size_t p = scan ? 0 : start; p < total; ++p) {
            run = occupied(p) ? 0 : run + 1;
            if (run != needed) continue;
            const size_t first = p + 1 - needed;
            for (size_t n = first; n <= p; ++n) mark(n, true);
            search_page = p + 1;
            live += bytes;
            return reinterpret_cast<void *>(base + first * granule);
        }
    }
    std::fprintf(stderr, "[kvm-code] exhausted allocation bytes=%zu live=%zu capacity=%zu\n", bytes, live, capacity);
    return nullptr;
}

int unmap(void *pointer, size_t bytes, void *) {
    guard held;
    const auto address = reinterpret_cast<uintptr_t>(pointer);
    if (!contains(address, bytes) || (((address - base) | bytes) & (granule - 1))) return -1;
    const size_t first = (address - base) / granule, count = bytes / granule;
    for (size_t n = first; n < first + count; ++n) if (!occupied(n)) return -1;
    for (size_t n = first; n < first + count; ++n) mark(n, false);
    live -= bytes;
    if (first < search_page) search_page = first;
    return 0;
}

void *map(size_t bytes, void *) { return claim(bytes); } // Linux commits on first touch

int protect(void *pointer, size_t bytes, MIR_mem_protect_t protection, void *) {
    // x86 keeps instruction fetch coherent with stores.
    if (!contains(reinterpret_cast<uintptr_t>(pointer), bytes) ||
        (protection != PROT_WRITE_EXEC && protection != PROT_READ_EXEC)) return -1;
    return 0;
}

int write_data(void *pointer, const void *data, size_t bytes, void *) {
    if (!data || !contains(reinterpret_cast<uintptr_t>(pointer), bytes)) return -1;
    std::memcpy(pointer, data, bytes);
    return 0;
}

MIR_code_alloc callbacks{map, unmap, protect, nullptr, write_data};
}

bool initialize(size_t bytes) {
    guard held;
    if (base) {
        if (bytes != capacity) return false;
        if (vm == generation()) return true;
        if (!add_memory(reinterpret_cast<void *>(base), capacity, true, true)) return false;
        vm = generation();
        return true;
    }
    if (!bytes || bytes > maximum_capacity || bytes % granule) return false;
    void *memory = mmap(nullptr, bytes, PROT_READ | PROT_WRITE | PROT_EXEC,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (memory == reinterpret_cast<void *>(-1)) { // mmap's MAP_FAILED
        std::fprintf(stderr, "[kvm-code] cannot reserve the %zu-byte code pool\n", bytes);
        return false;
    }
    if (!add_memory(memory, bytes, true, true)) {
        std::fprintf(stderr, "[kvm-code] cannot map the code pool into the VM\n");
        return false;
    }
    base = reinterpret_cast<uintptr_t>(memory);
    capacity = bytes;
    vm = generation();
    std::fprintf(stderr, "[kvm-code] stable host- and resident-executable pool %p + %zu bytes (reserved)\n", memory, capacity);
    return true;
}

MIR_code_alloc *allocator() { return &callbacks; }

bool contains(uintptr_t address, size_t bytes) {
    return base && bytes && address >= base && bytes <= capacity && address - base <= capacity - bytes;
}

size_t allocated_bytes() { guard held; return live; }
}
