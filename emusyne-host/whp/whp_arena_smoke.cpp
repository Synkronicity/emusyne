#include "whp_runtime.h"
#include "whp_heap_memory.h"
#include "mimalloc.h"
#include <cstdio>
#include <cstdlib>
namespace {
constexpr size_t block_bytes = 64ull << 20;
constexpr unsigned blocks = 20;
struct state { void *p[blocks]{}; unsigned allocated{}; } data;
int payload(void *) {
    for (unsigned i = 0; i < blocks; ++i) {
        data.p[i] = mi_malloc(block_bytes);
        if (!data.p[i]) return 2;
        auto *p = static_cast<unsigned char *>(data.p[i]);
        p[0] = static_cast<unsigned char>(i);
        p[block_bytes - 1] = static_cast<unsigned char>(i + 1);
        ++data.allocated;
    }
    for (unsigned i = 0; i < blocks; ++i) {
        auto *p = static_cast<unsigned char *>(data.p[i]);
        if (p[0] != i || p[block_bytes - 1] != i + 1) return 3;
    }
    return 0;
}
}
int main(int argc, char **argv) {
    const size_t mb = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 4096;
    if (!whp::heap_memory::initialize(mb << 20)) return 1;
    // Match frontend construction: initialize the allocator's NUMA/large-page
    // policy on the host before freezing its backing and entering the VM.
    void *warm = mi_malloc(block_bytes);
    if (!warm) return 1;
    mi_free(warm);
    if (!whp::initialize() ||
        !whp::heap_memory::register_allocations() || !whp::add_runtime_modules()) return 1;
    const int result = whp::enter(payload, nullptr);
    const bool stopped = whp::shutdown();
    if (stopped) for (unsigned i = 0; i < data.allocated; ++i) mi_free(data.p[i]);
    std::printf("WHP arena capacity=%zu MiB allocated=%u MiB result=%d\n",
                 mb, data.allocated * 64, result);
    return result == 0 && stopped ? 0 : 1;
}
