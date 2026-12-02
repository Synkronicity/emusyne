// Two vCPUs share one stage 1: a mapping one of them removes or makes read-only must stop the
// other at its very next access, though the other has just used it. And two vCPUs running a
// library page neither has run yet, at once, both fault on it: the second to handle its fault
// finds it mapped by the first and runs on.
#include "el1_host.h"
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <mach/mach_time.h>
#include <sys/mman.h>
#include <unistd.h>

namespace {
constexpr uint64_t window = 0x02000000;
constexpr size_t backing_bytes = 65536;
constexpr size_t first_page = 0, second_page = 32768;
constexpr uint64_t first_marker = 0x1111'2222'3333'4444ull, second_marker = 0x5555'6666'7777'8888ull;
constexpr unsigned warm_reads = 4096;

struct shared {
    unsigned char *backing{};
    std::atomic<unsigned> phase{}, arrived{};
    std::atomic<unsigned> read_faults{}, write_faults{}, failures{};
};
shared s;

void expect(bool ok) {
    if (!ok) s.failures.fetch_add(1, std::memory_order_relaxed);
}

constexpr unsigned abandoned = 99;

// A step the other vCPU never reaches is a failure, not a hang. A bounded spin (several seconds),
// not a clock: reading the clock traps out of the VM, and a vCPU that leaves it may come back on
// another core with a fresh TLB, which would hide a missing broadcast invalidation.
void wait_for(unsigned phase) {
    for (uint64_t n = 0; n < (1ull << 34); n++) {
        const unsigned now = s.phase.load(std::memory_order_acquire);
        if (now == phase || now == abandoned) return;
    }
    expect(false);
    s.phase.store(abandoned, std::memory_order_release);
}

// Both vCPUs call into a page of the system library at the same moment.
void together() {
    s.arrived.fetch_add(1, std::memory_order_acq_rel);
    for (uint64_t n = 0; n < (1ull << 34) && s.arrived.load(std::memory_order_acquire) < 2; n++) {}
    mach_timebase_info_data_t timebase{};
    expect(mach_timebase_info(&timebase) == KERN_SUCCESS && timebase.denom);
}

// The second vCPU's faults on the window page: map the second backing page writable and retry.
bool fault(void *, uint64_t address, uint64_t syndrome, el1::fault_context &) {
    if (address < window || address >= window + 4096) return false;
    if (syndrome & (1u << 6)) s.write_faults.fetch_add(1, std::memory_order_relaxed);
    else s.read_faults.fetch_add(1, std::memory_order_relaxed);
    return el1::map_resident_memory(window, s.backing + second_page, 4096, true);
}

int first(void *) {
    if (!el1::map_resident_memory(window, s.backing + first_page, 4096, true)) return 1;
    s.phase.store(1, std::memory_order_release);
    wait_for(2);
    if (!el1::unmap_resident_memory(window, 4096)) return 2;
    s.phase.store(3, std::memory_order_release);
    wait_for(4);
    if (!el1::protect_resident_memory(window, 4096, true, false)) return 3;
    s.phase.store(5, std::memory_order_release);
    wait_for(6);
    together();
    return 0;
}

int second(void *) {
    auto *const word = reinterpret_cast<volatile uint64_t *>(window);
    wait_for(1);
    uint64_t sum = 0;
    for (unsigned n = 0; n < warm_reads; n++) sum += *word;
    expect(sum == first_marker * warm_reads && s.read_faults.load() == 0);
    s.phase.store(2, std::memory_order_release);
    wait_for(3);
    // Unmapped by the other vCPU: this read faults, and the handler maps the second page.
    const unsigned reads_before = s.read_faults.load();
    expect(*word == second_marker && s.read_faults.load() == reads_before + 1);
    s.phase.store(4, std::memory_order_release);
    wait_for(5);
    // Made read-only by the other vCPU: this write faults, and the handler maps it writable again.
    const unsigned writes_before = s.write_faults.load();
    *word = first_marker;
    expect(s.write_faults.load() == writes_before + 1 && *word == first_marker);
    s.phase.store(6, std::memory_order_release);
    together();
    return 0;
}
} // namespace

int main() {
    if (getpagesize() != 16384) {
        std::printf("el1 vCPUs: needs 16 KiB host pages (Apple silicon); nothing to test\n");
        return 0;
    }
    s.backing = static_cast<unsigned char *>(
        mmap(nullptr, backing_bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0));
    if (s.backing == MAP_FAILED) return 1;
    std::memcpy(s.backing + first_page, &first_marker, sizeof first_marker);
    std::memcpy(s.backing + second_page, &second_marker, sizeof second_marker);
    const el1::resident_memory_backend backend{nullptr, &fault};
    if (!el1::set_vcpu_count(2) || !el1::add_resident_memory_backing(s.backing, backing_bytes) ||
        !el1::add_resident_memory_window(reinterpret_cast<void *>(window), 65536) ||
        !el1::set_resident_memory_backend(&backend)) {
        std::fprintf(stderr, "el1 vCPUs: set-up refused\n");
        return 1;
    }
    int second_rc = -1;
    // The second thread enters once the first holds the VM, so the first owns vCPU 0.
    std::thread other([&] {
        wait_for(1);
        second_rc = el1::enter(second, nullptr);
    });
    const int first_rc = el1::enter(first, nullptr);
    other.join();
    const bool closed = el1::shutdown();
    const unsigned failures = s.failures.load();
    std::printf("el1 vCPUs: first=%d second=%d closed=%d read-faults=%u write-faults=%u failures=%u\n",
                first_rc, second_rc, closed, s.read_faults.load(), s.write_faults.load(), failures);
    return first_rc || second_rc || !closed || failures ? 1 : 0;
}
