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
constexpr const char *pool_tag = "[kvm-code]";
#include "../resident/code_pool.inc"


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
