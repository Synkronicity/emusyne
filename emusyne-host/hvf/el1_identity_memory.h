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
void *reserve(size_t bytes, uint64_t preferred);
std::vector<span> intersections(uint64_t address, size_t bytes);
bool contains(uint64_t address, size_t bytes);
std::vector<span> snapshot();
void restore(std::vector<span> inventory);
}
