#pragma once
#include <cstddef>
#include <cstdint>
struct MIR_code_alloc;
namespace kvm::code_memory {
bool initialize(size_t capacity = 4ull << 30);
MIR_code_alloc *allocator();
bool contains(uintptr_t address, size_t bytes);
size_t allocated_bytes();
}
