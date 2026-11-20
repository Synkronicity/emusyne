#pragma once
#include <cstddef>
#include <cstdint>
namespace el1::heap_memory {
bool initialize();
bool register_current_allocations();
bool contains(uintptr_t address, size_t bytes);
size_t capacity_bytes();
}
