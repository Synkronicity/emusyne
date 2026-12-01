#ifndef EMUSYNE_HOST_MEMORY_RUNS_H
#define EMUSYNE_HOST_MEMORY_RUNS_H

#include <cstddef>
#include <cstdint>

namespace host_memory {

template<class Sink>
void protection_runs(const uint32_t *pages, size_t count, const uint8_t *flags, Sink sink,
                     uint8_t projection_mask = 3) {
    uint64_t first = 0, past = 0;
    uint8_t active = 0;
    for (size_t n = 0; n < count; ++n) {
        const uint64_t page = pages[n];
        const uint8_t mask = flags[page] & projection_mask;
        if (!mask) continue;
        if (active == mask && page == past) {
            ++past;
        } else if (active == mask && page + 1 == first) {
            first = page;
        } else {
            if (active) sink(first, past - first, active);
            first = page;
            past = page + 1;
            active = mask;
        }
    }
    if (active) sink(first, past - first, active);
}

}
#endif
