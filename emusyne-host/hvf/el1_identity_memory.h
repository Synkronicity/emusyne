#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace el1::identity_memory {
struct span { uint64_t address; size_t bytes; };
bool capture_startup();
bool capture_allocator(bool (*owns)(const void *));
bool capture_images_and_files();
bool capture_thread();
bool capture_environment();
bool add(void *address, size_t bytes);
// Memory made after the inventory that its rules would have owned, adopted at a guest's first
// touch: a regular file's mapping (the whole region, as at startup), or one page of the system
// allocator's (an ordinary read-write region libmalloc tagged as one it keeps).
bool adopt(uint64_t address);
void *reserve(size_t bytes, uint64_t preferred);
std::vector<span> intersections(uint64_t address, size_t bytes);
bool contains(uint64_t address, size_t bytes);
std::vector<span> snapshot();
void restore(std::vector<span> inventory);
}
