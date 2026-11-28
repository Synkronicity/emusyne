#pragma once
#include <cstddef>
namespace whp::heap_memory {
bool initialize(size_t capacity = 4ull << 30);
bool register_allocations();
size_t release_free();
}
