#pragma once
#include <cstdint>
#include <cstddef>
namespace el1::mapping_profile {
struct operation { uint64_t calls{}, pages{}, ticks{}; };
struct counters {
    operation map, protect, unmap;
    uint64_t noop{}, install{}, revoke{}, permission{}, rebind{}, table{};
    uint64_t leaf_walks{}, allocations{}, tlbi_page{}, tlbi_all{};
};
inline counters data;
inline bool active{};
inline uint64_t ticks() {
#if defined(__APPLE__) && defined(__aarch64__)
    uint64_t value;
    asm volatile("isb\n mrs %0, cntvct_el0" : "=r"(value)::"memory");
    return value;
#else
    return 0;
#endif
}

struct scope {
    operation *target;
    uint64_t start;
    scope(operation &op, size_t bytes, bool resident)
        : target(active && resident ? &op : nullptr), start(target ? ticks() : 0) {
        if (target) { ++target->calls; target->pages += bytes / 4096; }
    }

    ~scope() { if (target) target->ticks += ticks() - start; }
};
} // namespace el1::mapping_profile
