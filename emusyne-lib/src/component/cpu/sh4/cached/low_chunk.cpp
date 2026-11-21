#include <cstdio>
#include <cstdlib>

#include "helpers/test_env.h"
#include "../sh4.h"

#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
#endif

// macOS reserves the whole low 4GB as __PAGEZERO; Linux x86-64 has MAP_32BIT.
namespace SH4 {
#if defined(__linux__) && defined(__x86_64__)
// Linux x86-64: MAP_32BIT places a mapping in the first 2GB.
void *sh4_low_chunk_alloc(size_t bytes) {
    static const bool on = [] {
        const char *e = test_env("SH4_LOW_ARENA");
        return !e || atoi(e) != 0;
    }();
    if (!on) return nullptr;
    const size_t total = bytes + 4096;
    void *m = mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    void *p = m == MAP_FAILED ? nullptr : static_cast<u8 *>(m) + 4096;
    if (p) *static_cast<size_t *>(m) = total;
    static u32 logged = 0;
    if (logged < 4) {
        logged++;
        fprintf(stderr, "[blkpool] low-VA chunk %p (%zu KB)%s\n", p, bytes >> 10, p ? "" : " FAILED -> heap fallback");
    }
    return p;
}

void sh4_low_chunk_free(void *p) {
    if (!p) return;
    u8 *m = static_cast<u8 *>(p) - 4096;
    munmap(m, *reinterpret_cast<size_t *>(m));
}
#elif !(defined(_WIN32) && defined(__x86_64__))
void *sh4_low_chunk_alloc(size_t) { return nullptr; }
void sh4_low_chunk_free(void *) {}
#endif
} // namespace SH4
