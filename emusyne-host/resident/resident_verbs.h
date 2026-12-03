#pragma once
// A resident host's mapping verbs through the el1 API, for the resident mapping backend
// (boards/x86_resident.h's mappings). A guest's adapter adds its log tag and, if it reserves
// through the backend, reserve.
#include "el1_host.h"

namespace el1 {
struct resident_verbs {
    static bool register_backing(void *address, size_t bytes) { return add_resident_memory_backing(address, bytes); }
    static bool register_window(void *address, size_t bytes) { return add_resident_memory_window(address, bytes); }
    static bool register_reserved(void *address, size_t bytes) {
        return add_resident_memory_window(address, bytes) ||
               unmap_resident_memory(reinterpret_cast<uint64_t>(address), bytes);
    }
    static bool map(uint64_t va, const void *host, size_t bytes, bool writable) {
        return map_resident_memory(va, host, bytes, writable);
    }
    static bool protect(uint64_t va, size_t bytes, bool readable, bool writable) {
        return protect_resident_memory(va, bytes, readable, writable);
    }
    static bool unmap(uint64_t va, size_t bytes) { return unmap_resident_memory(va, bytes); }
};
} // namespace el1
