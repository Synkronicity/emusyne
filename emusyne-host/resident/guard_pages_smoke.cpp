// The guard pages on WHP and KVM (one VP, vCPU 0's set). Each page armed from guest code faults
// its next store to its own handler and to no other; two pages armed by the timer handler in one
// stop both fault at their next store (the flush stub's list); a page replaced at its index while
// armed is opened. WHP also: the FPU guard (index 1) released opens at its next store without a
// fault, and armed reaches the fault handler tagged fault_context::fpu_guard. Last, a guest stores
// where nothing claims the fault (reserved, inaccessible memory): its run stops and the runtime says
// why (abandoned_reason), as the frontends need to leave without hanging.
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "../whp/whp_runtime.h"
namespace rt = whp;
#else
#include <sys/mman.h>
#include "../kvm/kvm_runtime.h"
namespace rt = kvm;
#endif
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>

namespace {
constexpr unsigned pages = rt::guard_pages;
struct shared {
    alignas(4096) unsigned char page[pages][4096];
    alignas(4096) unsigned char spare[4096];
    alignas(4096) unsigned char fpu[4096];
    volatile unsigned hits[pages]{};
    volatile unsigned stray_faults{}, fpu_faults{}, timer_calls{}, timer_arms{};
    volatile bool timer_armed{};
    volatile uint64_t stores[pages]{}, armed_at[pages]{}, stray[pages]{};
    uint64_t frequency{};
};
shared *s;

void store(unsigned char *p) { asm volatile("movq $0, (%0)" :: "r"(p + 8) : "memory"); }

void *tag(unsigned i) { return reinterpret_cast<void *>(static_cast<uintptr_t>(i)); }

bool on_guard(void *opaque, uint64_t address, rt::fault_context &) {
    const auto i = static_cast<unsigned>(reinterpret_cast<uintptr_t>(opaque));
    if (i >= pages || address - reinterpret_cast<uint64_t>(s->page[i]) >= 4096) return false;
    s->hits[i] = s->hits[i] + 1;
    if (s->timer_armed) s->stray[i] = s->stores[i] - s->armed_at[i];
    rt::unprotect_guard(i);
    return true; // the store runs again, now writable
}

// A guard's handler that faults itself: that fault is delivered while this one's handler runs, whose frames and context have to be
// as they were. On memory the VM does not have yet; under WHP, which is given none while it runs, on a second guard page that the
// handler arms.
constexpr size_t fresh_bytes = 1 << 20;
unsigned char *fresh{};
volatile unsigned fresh_faults{}, deep_calls{};
volatile bool deep_ok{};

bool on_deep_guard(void *opaque, uint64_t address, rt::fault_context &context) {
    volatile uint64_t marks[128];
    for (unsigned i = 0; i != 128; ++i) marks[i] = 0x9e3779b97f4a7c15ull * (i + 1);
    const auto gpr = context.gpr;
    const uint64_t pc = context.pc, flags = context.flags, error = context.error;
#if defined(_WIN32)
    if (rt::protect_guard(2)) store(s->page[2]);
#else
    fresh[64 * 1024 * deep_calls] = 1;
#endif
    uint64_t changed = 0; // (no memcmp: a DLL's under Windows, which the VM does not have)
    for (size_t i = 0; i != gpr.size(); ++i) changed |= gpr[i] ^ context.gpr[i];
    bool same = !changed && pc == context.pc && flags == context.flags && error == context.error && address == context.address;
    for (unsigned i = 0; i != 128; ++i) same &= marks[i] == 0x9e3779b97f4a7c15ull * (i + 1);
    deep_ok = same && (deep_ok || !deep_calls);
    deep_calls = deep_calls + 1;
    return on_guard(opaque, address, context);
}

bool on_fault(void *, rt::fault_context &context) {
    if (context.address - reinterpret_cast<uint64_t>(fresh) < fresh_bytes) {
        fresh_faults = fresh_faults + 1;
        return rt::add_memory(reinterpret_cast<void *>(context.address & ~uint64_t{65535}), 65536, true);
    }
#if defined(_WIN32)
    if (context.error == rt::fault_context::fpu_guard &&
        context.address - reinterpret_cast<uint64_t>(s->fpu) < 4096) {
        s->fpu_faults = s->fpu_faults + 1;
        rt::unprotect_guard(rt::fpu_guard_index);
        return true;
    }
#else
    (void)context;
#endif
    s->stray_faults = s->stray_faults + 1;
    return false;
}

uint64_t on_timer(void *, uint64_t, uint64_t, const rt::timer_registers &registers) {
    s->timer_calls = s->timer_calls + 1;
    if (s->timer_armed) return 0;
    s->armed_at[1] = s->stores[1];
    s->armed_at[2] = s->stores[2];
    const bool first = registers.protect_guard(1);
    const bool second = registers.protect_guard(2); // the stub's list
    s->timer_arms = first + second;
    s->timer_armed = true;
    return 0; // one shot
}

// Guest code: each page armed alone faults once, only at its own store.
int one_by_one(void *) {
    for (unsigned i = 0; i != pages; ++i) {
        if (!rt::protect_guard(i)) return 10 + i;
        for (unsigned j = 0; j != pages; ++j)
            if (j != i) store(s->page[j]);
        if (s->hits[i]) return 20 + i;
        store(s->page[i]);
        if (s->hits[i] != 1) return 30 + i;
        store(s->page[i]);
        if (s->hits[i] != 1) return 40 + i;
    }
    return 0;
}

// Guest code: the timer arms pages 1 and 2 in one stop while both are written; each faults once
// at its next store.
int two_in_one_stop(void *) {
    const uint64_t start = rt::guest_counter();
    rt::schedule_service_timer(start + s->frequency / 1000);
    while ((s->hits[1] < 2 || s->hits[2] < 2) && rt::guest_counter() - start < s->frequency / 5) {
        store(s->page[1]);
        s->stores[1] = s->stores[1] + 1;
        store(s->page[2]);
        s->stores[2] = s->stores[2] + 1;
    }
    rt::unschedule_service_timer();
    if (s->timer_arms != 2) return 50;
    if (s->hits[1] != 2 || s->hits[2] != 2) return 51;
    // A store under way as the VP stopped counts after the arm.
    return s->stray[1] <= 1 && s->stray[2] <= 1 ? 0 : 52;
}

int deep_guards(void *) {
    const unsigned before = s->hits[3];
    for (unsigned i = 0; i != 8; ++i) {
        if (!rt::protect_guard(3)) return 90;
        store(s->page[3]);
        if (s->hits[3] != before + i + 1) return 91;
    }
    return 0;
}

unsigned char *nobodys{};
int store_nowhere(void *) { store(nobodys); return 80; } // its run stops at the store

int arm_three(void *) { return rt::protect_guard(3) ? 0 : 60; }
int write_three(void *) { store(s->page[3]); return s->hits[3] == 1 && !s->stray_faults ? 0 : 61; }

#if defined(_WIN32)
// Index 1's counts include its earlier pages': deltas.
whp::fpu_guard_stats fpu_before;
int fpu_guard(void *) {
    whp::protect_fpu_guard(true);
    whp::protect_fpu_guard(false);
    store(s->fpu); // released: opens without a fault
    auto stats = whp::get_fpu_guard_stats();
    if (stats.protects - fpu_before.protects != 1 || stats.late_opens - fpu_before.late_opens != 1 ||
        stats.hits != fpu_before.hits || s->fpu_faults) return 70;
    whp::protect_fpu_guard(true);
    store(s->fpu); // armed: the fault handler's, tagged
    stats = whp::get_fpu_guard_stats();
    return stats.protects - fpu_before.protects == 2 && stats.late_opens - fpu_before.late_opens == 1 &&
           stats.hits - fpu_before.hits == 1 && s->fpu_faults == 1 ? 0 : 71;
}
#endif
}

int main() {
#if defined(_WIN32)
    void *memory = VirtualAlloc(nullptr, sizeof(shared), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    void *memory = mmap(nullptr, sizeof(shared), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) memory = nullptr;
#endif
    if (!memory) return 1;
    s = new (memory) shared{};
    int failed = 0;
    const auto check = [&](bool ok, const char *what) {
        std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
        failed += !ok;
    };
    if (!rt::initialize() || !rt::add_memory(s, sizeof(shared), true) || !rt::set_fault_handler(nullptr, on_fault)) {
        std::fprintf(stderr, "guard pages: runtime setup failed\n");
        rt::shutdown();
        return 1;
    }
    bool registered = true;
    for (unsigned i = 0; i != pages; ++i) registered &= rt::set_guard_page(0, i, s->page[i], on_guard, tag(i));
    check(registered, "four guard pages registered on vCPU 0");
    check(!rt::set_guard_page(1, 0, s->spare, on_guard, tag(0)) && !rt::set_guard_page(0, pages, s->spare, on_guard, tag(0)) &&
          !rt::set_guard_page(0, 0, s->spare + 8, on_guard, tag(0)) && !rt::set_guard_page(0, 0, s->page[1], on_guard, tag(0)),
          "refused: another vCPU, an index past the set, a misaligned page, a page another index has");
    check(rt::current_vcpu() == 0, "current_vcpu is 0");

    int rc = rt::enter(one_by_one, nullptr);
    check(rc == 0, "each page armed from guest code faults once, at its own store only");
    if (rc) std::printf("  rc=%d hits=%u %u %u %u stray-faults=%u\n", rc, s->hits[0], s->hits[1], s->hits[2], s->hits[3],
                        s->stray_faults);

    // WHP calibrates its counter when the timer handler is set.
    const bool timer = rt::set_timer_handler(on_timer, nullptr);
    s->frequency = rt::guest_counter_frequency();
    rc = timer && s->frequency ? rt::enter(two_in_one_stop, nullptr) : -1;
    rt::set_timer_handler(nullptr, nullptr);
    check(rc == 0, "the timer arms two pages in one stop: each faults at its next store");
    std::printf("  rc=%d timer-calls=%u arms=%u hits=%u %u stray-stores=%llu %llu stores=%llu %llu\n", rc, s->timer_calls,
                s->timer_arms, s->hits[1], s->hits[2], (unsigned long long)s->stray[1], (unsigned long long)s->stray[2],
                (unsigned long long)s->stores[1], (unsigned long long)s->stores[2]);

    rc = rt::enter(arm_three, nullptr);
    const bool replaced = rc == 0 && rt::set_guard_page(0, 3, s->spare, on_guard, tag(3));
    rc = replaced ? rt::enter(write_three, nullptr) : -1;
    check(replaced && rc == 0, "a page replaced while armed is opened: its store does not fault");

#if defined(_WIN32)
    fpu_before = whp::get_fpu_guard_stats();
    rc = rt::set_fpu_guard_page(s->fpu) ? rt::enter(fpu_guard, nullptr) : -1;
    const auto stats = whp::get_fpu_guard_stats();
    check(rc == 0, "the FPU guard: released, a late open; armed, the fault handler's, tagged");
    std::printf("  rc=%d protects=%llu late-opens=%llu hits=%llu fpu-faults=%u\n", rc,
                (unsigned long long)(stats.protects - fpu_before.protects),
                (unsigned long long)(stats.late_opens - fpu_before.late_opens),
                (unsigned long long)(stats.hits - fpu_before.hits), s->fpu_faults);
    rt::set_fpu_guard_page(nullptr);
#endif
#if defined(_WIN32)
    const unsigned second = s->hits[2];
    rt::set_guard_page(0, 2, nullptr, nullptr, nullptr);
    const bool given = rt::set_guard_page(0, 2, s->page[2], on_guard, tag(2));
#else
    void *mapped = mmap(nullptr, fresh_bytes + 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    fresh = mapped == MAP_FAILED ? nullptr : reinterpret_cast<unsigned char *>((reinterpret_cast<uintptr_t>(mapped) + 65535) & ~uintptr_t{65535});
#endif
    rt::set_guard_page(0, 3, nullptr, nullptr, nullptr);
#if !defined(_WIN32)
    const bool given = fresh;
#endif
    const bool deep = given && rt::set_guard_page(0, 3, s->page[3], on_deep_guard, tag(3));
    rc = deep ? rt::enter(deep_guards, nullptr) : -1;
#if defined(_WIN32)
    fresh_faults = s->hits[2] - second;
#endif
    check(rc == 0 && deep_ok && fresh_faults == 8, "a guard's handler that faults itself keeps its frames and its context");
    std::printf("  rc=%d handler-calls=%u faults-in-them=%u\n", rc, deep_calls, fresh_faults);
    for (unsigned i = 0; i != pages; ++i) rt::set_guard_page(0, i, nullptr, nullptr, nullptr);
#if defined(_WIN32)
    nobodys = static_cast<unsigned char *>(VirtualAlloc(nullptr, 65536, MEM_RESERVE, PAGE_NOACCESS));
#else
    void *reserved = mmap(nullptr, 65536, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    nobodys = reserved == MAP_FAILED ? nullptr : static_cast<unsigned char *>(reserved);
#endif
    const bool clean_before = !rt::abandoned_reason();
    rc = nobodys ? rt::enter(store_nowhere, nullptr) : -2;
    const char *why = rt::abandoned_reason();
    check(clean_before && rc == -1 && why, "a store nothing claims: the run stops and the runtime says why");
    std::printf("  rc=%d reason: %s\n", rc, why ? why : "(none)");
    check(rt::shutdown(), "shutdown");
    std::printf("guard pages %s\n", failed ? "FAIL" : "PASS");
    return failed ? 1 : 0;
}
