#pragma once
#include <cstddef>
#include <cstdint>
namespace el1::heap_memory {
bool initialize();
bool register_current_allocations();
bool contains(uintptr_t address, size_t bytes);
// Whether the allocator (mimalloc) counts an address as its own (its segment map; nothing at the address is read).
bool allocator_owns(uintptr_t address);
size_t capacity_bytes();
}
