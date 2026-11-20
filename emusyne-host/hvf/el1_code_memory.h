#pragma once
#include <cstddef>
#include <cstdint>
struct MIR_code_alloc;
namespace el1::code_memory {
bool initialize();
MIR_code_alloc *allocator();
bool contains(uintptr_t address, size_t bytes);
uintptr_t boundary_after(uintptr_t address, uintptr_t limit);
size_t allocated_bytes();
// Only touched pages consume physical backing.
inline constexpr size_t capacity = 16ull << 30;
}
