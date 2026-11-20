// The EL1 checkpoint page: a loop stores into it; the host service timer arms it (read-only
// plus the guest-side TLB invalidation); the next store faults to the checkpoint handler, which
// disarms and resumes. Checks that arming stops the loop promptly and that it then runs on.
#include "el1_host.h"
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <thread>

namespace {
alignas(4096) unsigned char page[4096];
std::atomic<unsigned> hits{0}, arms{0};
std::atomic<uint64_t> fault_pc{0}, armed_counter{0}, hit_counter{0};
uint64_t stores_before = 0, stores_after = 0, frequency = 0;

bool on_checkpoint(void *, uint64_t address, el1::fault_context &context) {
    if (address != reinterpret_cast<uint64_t>(page + 4088)) return false;
    hits++;
    fault_pc = context.pc;
    hit_counter = el1::guest_counter();
    el1::unprotect_checkpoint();
    return true; // the store runs again, now writable
}

uint64_t on_timer(void *, uint64_t, uint64_t counter, const el1::timer_registers &registers) {
    if (registers.protect_checkpoint()) {
        arms++;
        armed_counter = counter;
    }
    return 0; // one shot
}

// Reports on the host side: printf of a double at EL1 allocates from memory EL1 has not mapped.
int payload(void *) {
    frequency = el1::guest_counter_frequency();
    const uint64_t start = el1::guest_counter();
    el1::schedule_service_timer(start + frequency / 1000);
    uint64_t before = 0, after = 0;
    while (el1::guest_counter() - start < frequency / 20) {
        asm volatile("str xzr, [%0]" :: "r"(page + 4088) : "memory");
        if (hits.load(std::memory_order_relaxed)) ++after; else ++before;
    }
    el1::unschedule_service_timer();
    stores_before = before;
    stores_after = after;
    return arms == 1 && hits == 1 && before > 0 && after > 0 ? 0 : 1;
}
}

int main() {
    int result = 1;
    std::thread worker([&] {
        if (!el1::set_checkpoint_page(page, on_checkpoint, nullptr)) { result = 3; return; }
        el1::set_timer_handler(on_timer, nullptr);
        result = el1::enter(payload, nullptr);
        if (!el1::shutdown()) result = 4;
    });
    worker.join();
    const double latency_us =
        hits && frequency ? (hit_counter - armed_counter) * 1e6 / frequency : -1.0;
    std::printf("checkpoint: arms=%u hits=%u stores-before=%llu stores-after=%llu "
                "arm-to-fault=%.2fus\n",
                arms.load(), hits.load(), (unsigned long long)stores_before,
                (unsigned long long)stores_after, latency_us);
    std::printf("EL1 checkpoint %s\n", result ? "FAIL" : "PASS");
    return result;
}
