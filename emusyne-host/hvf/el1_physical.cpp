#include "el1_physical.h"
#include <algorithm>
#include <cstdio>

#if defined(__APPLE__) && defined(__aarch64__)
namespace el1::physical_memory {
namespace {
constexpr size_t chunks = limit / chunk;
static_assert(chunks <= 65536, "a place is kept in 16 bits");
// A process chunk's place, by its number: 0 for none.
uint16_t places[process_limit / chunk]{};
size_t next = 1;

bool give(size_t count, size_t &first) {
    if (count > chunks - next) {
        std::fprintf(stderr, "[el1] the VM's %u-bit address space is used up: %zu MB more asked for, %llu MB in use\n",
                     address_bits, count * static_cast<size_t>(chunk >> 20),
                     static_cast<unsigned long long>(used_bytes() >> 20));
        return false;
    }
    first = next;
    next += count;
    return true;
}
}

uint64_t of(uint64_t address) {
    const uint64_t at = address < process_limit ? places[address / chunk] * chunk : nowhere;
    return at + (address & (chunk - 1));
}

bool place(uint64_t address, size_t bytes) {
    if (!bytes || address >= process_limit || bytes > process_limit - address) return false;
    const uint64_t last = (address + bytes - 1) / chunk;
    for (uint64_t c = address / chunk; c <= last; ++c) {
        size_t at;
        if (places[c]) continue;
        if (!give(1, at)) return false;
        places[c] = static_cast<uint16_t>(at);
    }
    return true;
}

size_t run(uint64_t address, size_t bytes) {
    const uint64_t start = of(address);
    size_t length = std::min<uint64_t>(bytes, chunk - (address & (chunk - 1)));
    while (length < bytes && of(address + length) == start + length) length += std::min<uint64_t>(bytes - length, chunk);
    return length;
}

uint64_t take(uint64_t bytes) {
    size_t at;
    if (!bytes || !give(static_cast<size_t>((bytes + chunk - 1) / chunk), at)) return 0;
    return at * chunk;
}

uint64_t used_bytes() { return next * chunk; }

void reset() {
    std::fill(std::begin(places), std::end(places), uint16_t{0});
    next = 1;
}
}
#endif
