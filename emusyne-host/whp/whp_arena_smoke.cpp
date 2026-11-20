#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "whp_runtime.h"
#include "whp_heap_memory.h"
#include "mimalloc.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
namespace {
constexpr size_t block_bytes = 64ull << 20;
constexpr unsigned blocks = 20;
constexpr size_t small_bytes = 4096;
constexpr unsigned small_blocks = 4096;
constexpr size_t early_huge_bytes = 24ull << 20;
struct state {
    void *p[blocks]{};
    unsigned allocated{};
    void *early[small_blocks]{};
    unsigned char *early_huge{};
    void *small[small_blocks]{};
} data;
std::atomic<unsigned> early_stage{};
// A frontend thread (a log copier, a worker) whose heap predates the arena; it outlives the VM run.
void early_thread() {
    for (auto &p : data.early) p = mi_malloc(small_bytes);
    data.early_huge = static_cast<unsigned char *>(mi_malloc(early_huge_bytes));
    if (data.early_huge) data.early_huge[0] = data.early_huge[early_huge_bytes - 1] = 0x3c;
    early_stage.store(1);
    while (early_stage.load() != 2) std::this_thread::yield();
}

int payload(void *) {
    // A huge block freed by a thread other than its owner is reset.
    if (!data.early_huge || data.early_huge[0] != 0x3c || data.early_huge[early_huge_bytes - 1] != 0x3c) return 6;
    mi_free(data.early_huge);
    data.early_huge = nullptr;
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
    // Pages of the segment the host made before the arena, committed only on use.
    for (auto &p : data.small) {
        p = mi_malloc(small_bytes);
        if (!p) return 4;
        std::memset(p, 0x5a, small_bytes);
    }
    // Frees into the early thread's segment.
    for (auto &p : data.early) { mi_free(p); p = nullptr; }
    for (auto &p : data.small) { mi_free(p); p = nullptr; }
    mi_collect(true);
    for (auto &p : data.small) {
        p = mi_malloc(small_bytes);
        if (!p) return 5;
        std::memset(p, 0xa5, small_bytes);
    }
    for (auto &p : data.small) { mi_free(p); p = nullptr; }
    return 0;
}
}

int main(int argc, char **argv) {
    const size_t mb = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 4096;
    std::thread early(early_thread);
    struct release {
        std::thread &thread;
        ~release() { early_stage.store(2); thread.join(); }
    } release_early{early};
    while (early_stage.load() != 1) std::this_thread::yield();
    // With a second thread alive this thread's first segment commits lazily.
    void *before = mi_malloc(64);
    if (!before) return 1;
    if (!whp::heap_memory::initialize(mb << 20)) return 1;
    // Match frontend construction: initialize the allocator's NUMA/large-page
    // policy on the host before freezing its backing and entering the VM.
    void *warm = mi_malloc(block_bytes);
    if (!warm) return 1;
    mi_free(warm);
    if (!whp::initialize() ||
        !whp::heap_memory::register_allocations() || !whp::add_runtime_modules()) return 1;
    int result = whp::enter(payload, nullptr);
    const bool stopped = whp::shutdown();
    // The arena reserved before the heap's gives out no segments.
    const auto reservation = [](const void *p) {
        MEMORY_BASIC_INFORMATION info{};
        return VirtualQuery(p, &info, sizeof info) ? info.AllocationBase : nullptr;
    };
    for (unsigned i = 0; !result && i < data.allocated; ++i)
        if (reservation(data.p[i]) == reservation(before)) result = 7;
    if (stopped) for (unsigned i = 0; i < data.allocated; ++i) mi_free(data.p[i]);
    mi_free(before);
    std::printf("WHP arena capacity=%zu MiB allocated=%u MiB result=%d\n",
                 mb, data.allocated * 64, result);
    return result == 0 && stopped ? 0 : 1;
}
