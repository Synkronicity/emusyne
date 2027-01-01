#include "kvm_runtime.h"
#include "../resident/host_service_ids.h"
#include "helpers/test_env.h"
#include "kvm_code_memory.h"
#include "sysv_unwind.h"
#include <algorithm>
#include <initializer_list>
#include <atomic>
#include <mutex>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <fcntl.h>
#include <new>
#include <cpuid.h>
#include <linux/futex.h>
#include <linux/kvm.h>
#include <asm/kvm_para.h>
#include <malloc.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <string>
#include <sys/uio.h>
#include <sys/socket.h>
#include <unistd.h>
#include <chrono>
#include <thread>
#include <vector>
#include <x86intrin.h>

namespace kvm {
extern "C" { __attribute__((weak)) volatile unsigned char x86_guest_ts = 0; }
extern "C" void kvm_guest_entry();
extern "C" void kvm_payload_return();
extern "C" int kvm_host_call(unsigned id, void *request);
extern "C" void kvm_service_return();
extern "C" void kvm_service_return_flush();
extern "C" void kvm_syscall();
extern "C" void kvm_unhandled();
extern "C" void kvm_timer_interrupt();
extern "C" void kvm_wake_interrupt();
extern "C" void kvm_spurious_interrupt();
extern "C" void kvm_checkpoint_flush();
extern "C" void kvm_checkpoint_flush_end();
extern "C" void kvm_divide_error();
extern "C" void kvm_debug_trap();
extern "C" void kvm_x87_error();
extern "C" void kvm_simd_error();
extern "C" void kvm_device_not_available();
extern "C" void kvm_page_fault();
extern "C" void kvm_general_protection();
extern "C" void kvm_flush_resume();
extern "C" void kvm_flush_resume_saved();
extern "C" void kvm_flush_resume_done();
extern "C" void kvm_flush_resume_end();
extern "C" unsigned char kvm_flush_frames[];
extern "C" void kvm_flush_interrupt();
// What the flush vector's entry reads and writes: the tables' generation, moved by an edit another VP's TLB may not outlive (while
// several VPs exist), and each VP's line: the generation its TLB was last flushed at, the newest one it must have (an edit of a
// window only some VPs use concerns those: window_used), and its paravirtual EOI flag
// (KVM_FEATURE_PV_EOI: KVM sets bit 0 when it injects an interrupt whose EOI can be skipped; the handler then clears it instead of
// writing the EOI MSR).
struct alignas(64) flush_line {
    std::atomic<uint64_t> seen{};
    volatile uint32_t eoi_flag{};
    bool eoi_enabled{};
    std::atomic<uint64_t> needed{};
    bool behind() const { return needed.load(std::memory_order_seq_cst) > seen.load(std::memory_order_seq_cst); }
};
static_assert(sizeof(flush_line) == 64);
extern "C" {
std::atomic<uint64_t> kvm_tables_generation{1};
flush_line kvm_flush_lines[max_vps];
}
// The same entries for a host with AVX-512's state (kvm_extended_state): they save it as well.
extern "C" void kvm_timer_interrupt_extended();
extern "C" void kvm_wake_interrupt_extended();
extern "C" void kvm_divide_error_extended();
extern "C" void kvm_debug_trap_extended();
extern "C" void kvm_x87_error_extended();
extern "C" void kvm_simd_error_extended();
extern "C" void kvm_device_not_available_extended();
extern "C" void kvm_page_fault_extended();
extern "C" void kvm_general_protection_extended();
// And for a CPU without AVX (kvm_avx false): no YMM state to keep, none of its instructions.
extern "C" void kvm_timer_interrupt_sse();
extern "C" void kvm_wake_interrupt_sse();
extern "C" void kvm_divide_error_sse();
extern "C" void kvm_debug_trap_sse();
extern "C" void kvm_x87_error_sse();
extern "C" void kvm_simd_error_sse();
extern "C" void kvm_device_not_available_sse();
extern "C" void kvm_page_fault_sse();
extern "C" void kvm_general_protection_sse();
extern "C" {
bool kvm_extended_state = false;
bool kvm_avx = true;
uint32_t kvm_extended_parts[3][2] = {};
extern const uint32_t kvm_c_mxcsr = 0x1F80;
// The flush stub's list: the guard pages a stopped VP invalidates before it goes on (0: none).
uint64_t kvm_guard_flush[kvm::guard_pages] = {};
uint64_t kvm_checkpoint_return = 0;
}

namespace {
constexpr size_t page = 4096;
constexpr uint64_t pte_present = 1, pte_writable = 2, pte_large = 0x80, pte_nx = uint64_t{1} << 63;
constexpr size_t large_page = 2ull << 20;
// Software bit
constexpr uint64_t pte_parked = uint64_t{1} << 9;
constexpr uint64_t pte_address = 0x000ffffffffff000ull;
constexpr size_t pool_bytes = 128ull << 20;
constexpr uint64_t pool_physical = 0x100000;
constexpr size_t arena_bytes = 2ull << 20;
constexpr size_t stack_bytes = 8ull << 20;
constexpr unsigned fill_service = host_memory::service_id::fill, commit_service = host_memory::service_id::commit;
constexpr unsigned apic_timer_vector = 0xF0, apic_wake_vector = 0xF1, apic_flush_vector = 0xF2, apic_spurious_vector = 0xFF;
constexpr uint32_t msr_apic_base = 0x1B, msr_tsc_deadline = 0x6E0, msr_x2apic_eoi = 0x80B,
                   msr_x2apic_svr = 0x80F, msr_x2apic_icr = 0x830, msr_x2apic_lvt_timer = 0x832;

struct region { uintptr_t hva; size_t bytes; uint64_t gpa; bool writable; uint32_t slot; };
// Guest-physical address width: CPUID 0x80000008, the host's, which the VM shares.
uint64_t physical_limit() {
    static const uint64_t limit = [] {
        unsigned a = 0, b, c, d;
        if (!__get_cpuid(0x80000008, &a, &b, &c, &d) || (a & 0xff) < 36) return uint64_t{1} << 36;
        return uint64_t{1} << (a & 0xff);
    }();
    return limit;
}

uint8_t *kept_pool{}, *kept_arena{}, *kept_stack{};
struct runtime {
    int kvm = -1, vm = -1, vcpu = -1;
    kvm_run *run{};
    size_t run_bytes{};
    bool initialized{}, running{}, scanned{};
    pid_t owner{};
    uint8_t *pool{}, *arena{}, *stack{};
    size_t pool_used{};
    uint64_t *root{};
    uint64_t next_physical{uint64_t{1} << 32}; // above 4 GiB: the local APIC page stays free
    uint32_t next_slot{};
    std::array<region, 16384> regions{};
    size_t region_count{};
    std::array<host_service_handler, 64> services{};
    fault_handler fault{};
    void *fault_opaque{};
    bool in_fault{};
    bool tables_dirty{};
    uint64_t tsc_hz{};
    uint64_t faults{}, mappings{}, service_flushes{};
    exit_stats exits{};
    std::array<uint64_t, 512> syscalls{};
} state;
uint64_t vm_generation{};

// The handlers are every VP's; each VP's own timer state is in vp_apics.
struct resident_apic_state {
    timer_handler handler{};
    void *opaque{};
    timer_handler wake_handler{};
    void *wake_opaque{};
    timer_handler kick_handler{};
    void *kick_opaque{};
    resident_timer_stats stats{};
} apic;
struct guard_state {
    uint64_t page{};
    checkpoint_handler handler{};
    void *opaque{};
    volatile bool armed{};
    // Wanted protected. Armed and not wanted: its next store opens it (a late open). Wanted and
    // not armed: armed once its page is mapped (a fill).
    bool wanted{};
    uint64_t arms{}, hits{}, late_opens{};
};
guard_state guards[guard_pages];
// ---- Several VPs (kvm_runtime.h). Until a second VP is made every path is the one VP's as it was: no lock, no
// generation, no thread-local read (many_vps).
constexpr size_t vp_tss_bytes = 4096, vp_ist1_bytes = 256ull << 10, vp_ist2_bytes = 1ull << 20;
constexpr size_t vp_block_bytes = vp_tss_bytes + vp_ist1_bytes + vp_ist2_bytes + stack_bytes;
constexpr uint64_t tss_selector(unsigned vp) { return 0x18 + 16 * uint64_t{vp}; }
constexpr unsigned host_function_service = host_memory::service_id::host_function;
thread_local unsigned tl_vp = ~0u;
std::atomic<bool> many_vps{};
inline unsigned vp_index() {
    if (!many_vps.load(std::memory_order_relaxed)) return 0;
    const unsigned vp = tl_vp;
    return vp == ~0u ? 0 : vp;
}
struct vp_slot {
    int fd = -1;
    kvm_run *run{};
    uint8_t *block{}; // a VP after the first: its TSS, IST1, IST2 and run stack, in that order
    pid_t tid{};
    bool created{}, entered{};
    std::atomic<bool> running{};
    // A kick its host side takes (vp_kick where no IPI carries it), in the run loop before it enters; one its VM side's
    // edit of the tables put off (after_tables_release).
    std::atomic<bool> kick_pending{}, kick_deferred{};
    // A flush its own host side asked for (a guard armed from there); asleep at a hlt, where an edit neither stops nor
    // waits for it: it looks at the tables' generation as it wakes (wake_translations).
    std::atomic<bool> flush_requested{}, sleeps_at_hlt{};
    // vp_sleep's futex word (1: woken) and whether it waits on it.
    std::atomic<uint32_t> host_woken{};
    std::atomic<bool> host_sleeping{};
    std::atomic<uint64_t> deadline{};
    std::atomic<bool> report{}; // KVM_VP_WATCH's: where it stands, said at its next stop
    std::atomic<bool> sample{}; // KVM_VP_PROFILE's
    std::atomic<bool> inside{}; // its thread is between the start of a run and its end
};
std::array<vp_slot, max_vps> vp_slots{};
std::atomic<unsigned> vps_bound{1}; // VP 0 the first thread to enter unprepared; prepared ones from 1
std::atomic<bool> vp0_taken{};
bool vp_in_fault[max_vps]{};
// Each VP's local APIC timer and wakes (apic holds the handlers).
struct vp_apic_state {
    bool configured{};
    volatile uint64_t armed{}, nap_until{};
    volatile uint64_t wanted{}; // several VPs: the deadline asked for; the APIC may hold an earlier one, which arms it
    std::atomic<bool> woken{}, halted{};
};
std::array<vp_apic_state, max_vps> vp_apics{};
inline vp_apic_state &my_apic() { return vp_apics[vp_index()]; }
uint64_t pending_generation{}; // under the lock
uint32_t pending_vps{};        // the VPs its edits concern
// The lock: one editor at a time, the same thread again (nested edits, a fill inside an edit's fault), interrupts off
// inside the VM while it is held (no interrupt on the holder's VP takes it again).
std::atomic<uintptr_t> tables_owner{};
unsigned tables_depth{};
uint64_t tables_flags{};
thread_local char tl_identity;
inline uintptr_t this_thread_identity() { return reinterpret_cast<uintptr_t>(&tl_identity); }
struct vp_counts_state {
    std::atomic<uint64_t> remote_invalidations{}, remote_alone{}, remote_kicks{}, entry_flushes{}, guard_faults{}, guard_arms{}, host_flushes{}, flush_ipis{}, window_edits{}, other_edits{};
} vp_counts;
std::atomic<uint64_t> progress_marks{};
pid_t process_id{};
// Test switches, read once as the VM is made. The run loop's host side runs while its VP is stopped anywhere, inside C's locks too:
// it takes no lock the VP's own side may hold, so no function's static (its guard is such a lock), no stdio and no allocation.
struct {
    bool flush_from_host{}; // KVM_FLUSH_FROM_HOST=1: every flush by KVM
    bool flush_by_stop{};   // KVM_FLUSH_BY_STOP=1: other VPs flushed by stopping them, as at first
    bool exact_timers{};    // KVM_EXACT_TIMERS=1: the APIC written at every arm
    bool syscall_trace{};   // KVM_SYSCALL_TRACE=1: every forwarded call and its result
    bool all_windows{};     // KVM_WINDOW_FLUSHES=0: an edit of a window flushes every VP, as before 2026-12-28
} switches;
void (*vp_kick_fn)(void *, uint64_t){};
void *vp_kick_opaque{};
struct vp_guard {
    uint64_t page{};
    vp_guard_handler handler{};
    void *opaque{};
    bool armed{}, wanted{};
};
std::array<std::array<vp_guard, vp_guard_count>, max_vps> vp_guards{};
std::atomic<bool> vp_guards_used{};
// What a VP after the first is made with: VP 0's (initialize).
struct vp_template {
    kvm_sregs sregs{};
    struct { kvm_cpuid2 header; kvm_cpuid_entry2 entries[256]; } cpuid{};
    bool xsave{};
    uint64_t xcr0{};
    uintptr_t ist_lift{};
} vp_made_as;

int tables_busy = 0;
void tables_lock();
void tables_unlock();
struct tables_guard {
    bool locked{};
    tables_guard() {
        __atomic_add_fetch(&tables_busy, 1, __ATOMIC_RELAXED);
        asm volatile("" ::: "memory");
        if (many_vps.load(std::memory_order_acquire)) tables_lock(), locked = true;
    }
    ~tables_guard() {
        if (locked) tables_unlock();
        asm volatile("" ::: "memory");
        __atomic_sub_fetch(&tables_busy, 1, __ATOMIC_RELAXED);
    }
};
constexpr uint32_t every_vp = ~0u;
void remote_invalidate(uint64_t generation, uint32_t vps);
// A present entry changed: with several VPs, the tables' generation moved and the TLB of every other VP it concerns flushed before
// the outermost edit returns (at once where no edit holds the lock).
void note_changed_present(uint32_t vps = every_vp) {
    if (!many_vps.load(std::memory_order_relaxed)) return;
    const uint64_t generation = kvm_tables_generation.fetch_add(1, std::memory_order_seq_cst) + 1;
    if (tables_owner.load(std::memory_order_relaxed) == this_thread_identity()) pending_generation = generation, pending_vps |= vps;
    else remote_invalidate(generation, vps);
}
// The guest windows and the VPs that have used each (window_used), under the tables' lock. A guest thread's window is its own VP's
// alone: Far Cry 3 takes some 5000 pages a second out of its threads' windows, and each had flushed every running VP.
struct window_users {
    uint64_t begin{}, end{};
    uint32_t vps{};
};
std::array<window_users, 72> windows{};
unsigned windows_known{}, windows_last{};
std::array<uint32_t, 32> window_user_vps{}; // the VP of each user that has called
uint32_t vps_using(uint64_t begin, uint64_t end) {
    if (windows_last < windows_known && begin >= windows[windows_last].begin && end <= windows[windows_last].end) return windows[windows_last].vps;
    for (unsigned i = 0; i < windows_known; ++i)
        if (begin >= windows[i].begin && end <= windows[i].end) return windows_last = i, windows[i].vps;
    return every_vp;
}
// KVM_RUN returns at once: immediate_exit, then a signal to the vCPU thread.
constexpr unsigned dynamic_service = host_memory::service_id::dynamic;
struct dynamic_timer_state {
    alignas(64) volatile uint64_t target{};
    alignas(64) volatile int fired{};
    volatile int stop{};
    uint64_t grace{};
    timer_handler handler{};
    void *opaque{};
    pthread_t thread{}, vcpu_thread{};
    bool thread_running{};
    uint64_t stops{}, handled{}, stale{}, waits{};
} dynamic;
constexpr int kick_signal_offset = 3;
struct profiler_state {
    FILE *file{};
    uint64_t period_ns{};
    volatile int stop{};
    pthread_t thread{};
    bool running{};
    bool tried{}; // a start was attempted: a failed one is not retried; shutdown of a running one clears it
    volatile int pending{};
    uint64_t samples{};
} profiler;
std::atomic<bool> wakes_open{};
std::atomic<unsigned> wakes_under_way{};

bool fail(const char *what) {
    std::fprintf(stderr, "[kvm] %s failed: %s\n", what, std::strerror(errno));
    return false;
}

inline void wrmsr(uint32_t msr, uint64_t value) {
    asm volatile("wrmsr" ::"c"(msr), "a"(static_cast<uint32_t>(value)),
                 "d"(static_cast<uint32_t>(value >> 32)) : "memory");
}

inline void invlpg(uint64_t va) { asm volatile("invlpg (%0)" ::"r"(va) : "memory"); }

inline void reload_cr3() {
    uint64_t cr3;
    asm volatile("mov %%cr3, %0; mov %0, %%cr3" : "=r"(cr3)::"memory");
}

uint64_t *table_at(uint64_t physical) { return reinterpret_cast<uint64_t *>(state.pool + (physical - pool_physical)); }

uint64_t table_alloc() {
    if (state.pool_used + page > pool_bytes) return 0;
    const uint64_t physical = pool_physical + state.pool_used;
    std::memset(state.pool + state.pool_used, 0, page);
    state.pool_used += page;
    return physical;
}

// INVLPG of any address in a large page drops its entry.
bool split_large(uint64_t &entry) {
    const uint64_t physical = table_alloc();
    if (!physical) return false;
    uint64_t *leaves = table_at(physical);
    const uint64_t base = entry & 0x000fffffffe00000ull, flags = entry & (pte_writable | pte_nx | pte_parked);
    const uint64_t present = entry & pte_present;
    for (unsigned n = 0; n < 512; ++n) leaves[n] = (base + n * page) | flags | present;
    entry = physical | pte_present | pte_writable;
    return true;
}

uint64_t *leaf_for(uint64_t va, bool create) {
    uint64_t *table = state.root;
    for (int level = 3; level > 0; --level) {
        const unsigned index = (va >> (12 + 9 * level)) & 511;
        if (level == 1 && (table[index] & pte_large) && !split_large(table[index])) return nullptr;
        if (!(table[index] & pte_present)) {
            if (!create) return nullptr;
            const uint64_t physical = table_alloc();
            if (!physical) return nullptr;
            table[index] = physical | pte_present | pte_writable;
        }
        table = table_at(table[index] & pte_address);
    }
    return &table[(va >> 12) & 511];
}

// changed: entries that were present (a new entry needs nothing: x86 caches no non-present one).
void invalidate(uint64_t va, size_t pages, bool changed = false) {
    if (changed) note_changed_present();
    if (!resident()) {
        if (!many_vps.load(std::memory_order_relaxed)) state.tables_dirty = true;
        return;
    }
    if (pages > 64) { reload_cr3(); return; }
    for (size_t n = 0; n < pages; ++n) invlpg(va + n * page);
}

// A TLB update only for a translation that was present and changed:
// x86 caches no non-present entry.
class tlb_updates {
    const bool resident_ = resident(), full_;
    bool changed_{}, noted_{};
    const uint64_t begin_, end_;
public:
    tlb_updates(uint64_t va, size_t bytes) : full_(bytes > 16 * page), begin_(va), end_(va + bytes) {}
    void replace(uint64_t &entry, uint64_t value, uint64_t va) {
        const uint64_t was = entry;
        entry = value;
        if (!(was & pte_present)) return;
        // Another VP's older translation matters only where the entry lost something. Given the right to write, that VP
        // faults at its next write there and is sent back (stale_write_fault).
        const bool lost = !(value & pte_present) || ((was ^ value) & (pte_address | pte_large)) || (was & ~value & pte_writable) || (~was & value & pte_nx);
        if (lost && !noted_) noted_ = true, note_changed_present(vps_using(begin_, end_));
        if (!resident_) { if (!many_vps.load(std::memory_order_relaxed)) state.tables_dirty = true; }
        else if (full_) changed_ = true;
        else invlpg(va);
    }

    ~tlb_updates() { if (changed_) reload_cr3(); }
};
constexpr uint64_t pte_accessed_dirty = 0x60; // the hardware's A/D
uint64_t *directory_entry(uint64_t va, bool create, uint64_t &range_end) {
    uint64_t *table = state.root;
    for (unsigned shift : {39u, 30u}) {
        range_end = (va | ((uint64_t{1} << shift) - 1)) + 1;
        uint64_t &entry = table[(va >> shift) & 511];
        if (!(entry & pte_present)) {
            if (!create) return nullptr;
            const uint64_t physical = table_alloc();
            if (!physical) return nullptr;
            entry = physical | pte_present | pte_writable;
        }
        table = table_at(entry & pte_address);
    }
    range_end = (va | (large_page - 1)) + 1;
    return &table[(va >> 21) & 511];
}

// INVLPG anywhere in a large page drops its entry.
uint64_t *leaf_table(uint64_t &entry, bool create, bool &failed) {
    if (entry & pte_large) {
        if (!split_large(entry)) { failed = true; return nullptr; }
        return table_at(entry & pte_address);
    }
    if (!(entry & pte_present)) {
        if (!create) return nullptr;
        const uint64_t physical = table_alloc();
        if (!physical) { failed = true; return nullptr; }
        entry = physical | pte_present | pte_writable;
    }
    return table_at(entry & pte_address);
}

const region *region_for(uintptr_t hva) {
    size_t lo = 0, hi = state.region_count;
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        const auto &r = state.regions[mid];
        if (hva < r.hva) hi = mid;
        else if (hva - r.hva >= r.bytes) lo = mid + 1;
        else return &r;
    }
    return nullptr;
}

bool add_slot(uintptr_t hva, size_t bytes, uint64_t gpa) {
    kvm_userspace_memory_region slot{state.next_slot, 0, gpa, bytes, hva};
    if (ioctl(state.vm, KVM_SET_USER_MEMORY_REGION, &slot) < 0) return fail("KVM_SET_USER_MEMORY_REGION");
    ++state.next_slot;
    return true;
}

bool insert_region(uintptr_t hva, size_t bytes, uint64_t gpa, bool writable) {
    if (state.region_count == state.regions.size()) { std::fprintf(stderr, "[kvm] region table full\n"); return false; }
    size_t at = 0;
    while (at < state.region_count && state.regions[at].hva < hva) ++at;
    std::memmove(&state.regions[at + 1], &state.regions[at], (state.region_count - at) * sizeof(region));
    state.regions[at] = {hva, bytes, gpa, writable, state.next_slot - 1};
    ++state.region_count;
    return true;
}

bool give_range(uintptr_t hva, size_t bytes, bool writable, bool executable) {
    uint64_t gpa = (state.next_physical + (2ull << 20) - 1) & ~((2ull << 20) - 1);
    gpa += hva & ((2ull << 20) - 1);
    if (gpa + bytes > physical_limit()) { std::fprintf(stderr, "[kvm] guest-physical space exhausted\n"); return false; }
    if (!add_slot(hva, bytes, gpa) || !insert_region(hva, bytes, gpa, writable)) return false;
    state.next_physical = gpa + bytes;
    const uint64_t flags = pte_present | (writable ? pte_writable : 0) | (executable ? 0 : pte_nx);
    for (size_t off = 0; off < bytes;) {
        const uintptr_t va = hva + off;
        if (!(va & (large_page - 1)) && bytes - off >= large_page) {
            uint64_t *table = state.root;
            bool ok = true;
            for (int level = 3; level > 1 && ok; --level) {
                const unsigned index = (va >> (12 + 9 * level)) & 511;
                if (!(table[index] & pte_present)) {
                    const uint64_t physical = table_alloc();
                    if (!physical) { ok = false; break; }
                    table[index] = physical | pte_present | pte_writable;
                }
                table = table_at(table[index] & pte_address);
            }
            const unsigned index = (va >> 21) & 511;
            if (ok && !(table[index] & pte_present)) {
                table[index] = (gpa + off) | flags | pte_large;
                off += large_page;
                continue;
            }
        }
        uint64_t *leaf = leaf_for(va, true);
        if (!leaf) { std::fprintf(stderr, "[kvm] page-table pool exhausted\n"); return false; }
        *leaf = (gpa + off) | flags;
        off += page;
    }
    invalidate(hva, bytes / page);
    return true;
}

bool give_uncovered(uintptr_t lo, uintptr_t hi, bool writable, bool executable) {
    for (uintptr_t at = lo; at < hi;) {
        if (const region *r = region_for(at)) { at = std::min<uintptr_t>(hi, r->hva + r->bytes); continue; }
        uintptr_t end = hi;
        for (size_t n = 0; n < state.region_count; ++n)
            if (state.regions[n].hva > at && state.regions[n].hva < end) { end = state.regions[n].hva; break; }
        if (!give_range(at, end - at, writable, executable)) return false;
        at = end;
    }
    return true;
}

bool scan_maps(uintptr_t only, bool &found) {
    found = false;
    const int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return fail("open /proc/self/maps");
    struct closer { int fd; ~closer() { close(fd); } } closes{fd};
    char chunk[65536];
    size_t held = 0;
    for (bool at_end = false; !at_end;) {
        const ssize_t got = read(fd, chunk + held, sizeof chunk - 1 - held);
        if (got < 0) {
            if (errno == EINTR) continue;
            return fail("read /proc/self/maps");
        }
        at_end = got == 0;
        held += static_cast<size_t>(got);
        chunk[held] = 0;
        char *line = chunk;
        for (;;) {
            char *const eol = std::strchr(line, '\n');
            if (eol) *eol = 0;
            else if (!at_end || !*line) break;
            unsigned long lo = 0, hi = 0;
            char perms[5] = {};
            if (std::sscanf(line, "%lx-%lx %4s", &lo, &hi, perms) != 3 || std::strlen(perms) != 4) {
                std::fprintf(stderr, "[kvm] unreadable /proc/self/maps line: %s\n", line);
                return false;
            }
            const bool skip = std::strstr(line, "[vsyscall]") || (perms[0] != 'r' && perms[2] != 'x');
            if (!skip && (!only || (only >= lo && only < hi))) {
                if (only) found = true;
                if (!give_uncovered(lo, hi, perms[1] == 'w', perms[2] == 'x')) return false;
            }
            line = eol ? eol + 1 : line + std::strlen(line);
        }
        held = static_cast<size_t>(chunk + held - line);
        std::memmove(chunk, line, held);
    }
    return true;
}

struct fill_request { uint64_t address; };
int host_fill(void *, void *request) noexcept {
    tables_guard busy;
    const auto address = static_cast<fill_request *>(request)->address & ~uint64_t{page - 1};
    if (region_for(address)) return -1;
    bool found{};
    if (!scan_maps(address, found) || !found) return -1;
    ++state.exits.fills;
    // A guard page wanted before it was mapped.
    for (unsigned i = 0; i != guard_pages; ++i)
        if (guards[i].page && guards[i].wanted && !guards[i].armed) protect_guard(i);
    if (many_vps.load(std::memory_order_relaxed))
        for (unsigned i = 0; i != vp_guard_count; ++i) {
            const vp_guard &g = vp_guards[vp_index()][i];
            if (g.page && g.wanted && !g.armed) protect_vp_guard(i);
        }
    return 0;
}

// run_on_host's service: the function, on the calling VP's host side.
struct host_function_request { int (*fn)(void *); void *context; };
int host_function(void *, void *request) noexcept {
    const auto &r = *static_cast<host_function_request *>(request);
    return r.fn(r.context);
}

int host_commit(void *, void *) noexcept { return 0; }

// KVM logs the VM's writes to the slot. With the manual-protect capability, initially set, no
// page is write-protected until its bit clears: one in-kernel fault, no exit, at the first write
// after. Host-side writes into the range are not the VM's and KVM never sees them.
struct write_log_state {
    bool on{};
    uint32_t slot{};
    uint64_t slot_pages{};
    uintptr_t base{};
    uint64_t pages{}, first{};
    std::vector<uint64_t> slot_bits, clear_bits, host_written;
    bool host_all{};
    uint64_t host_marks{}, host_all_marks{};
} wlog;
void mark_host_write(uint64_t p, uint64_t n) {
    if (!wlog.on || !n) return;
    const uint64_t end = wlog.base + wlog.pages * page;
    const uint64_t lo = std::max<uint64_t>(p, wlog.base), hi = std::min<uint64_t>(p + n, end);
    if (lo >= hi) return;
    for (uint64_t at = (lo - wlog.base) >> 12; at <= (hi - 1 - wlog.base) >> 12; ++at)
        wlog.host_written[at >> 6] |= uint64_t{1} << (at & 63);
    ++wlog.host_marks;
}

bool in_write_log(uint64_t p) { return wlog.on && p >= wlog.base && p - wlog.base < wlog.pages * page; }

void mark_host_iov(const iovec *iov, uint64_t count, uint64_t bytes) {
    for (uint64_t n = 0; n < count && bytes; ++n) {
        const uint64_t take = std::min<uint64_t>(bytes, iov[n].iov_len);
        mark_host_write(reinterpret_cast<uint64_t>(iov[n].iov_base), take);
        bytes -= take;
    }
}

void note_forwarded_writes(long nr, const kvm_regs &r, long result) {
    if (!wlog.on) return;
    switch (nr) {
        case SYS_read: case SYS_pread64: case SYS_recvfrom:
            if (result > 0) mark_host_write(r.rsi, static_cast<uint64_t>(result));
            return;
        case SYS_getrandom:
            if (result > 0) mark_host_write(r.rdi, static_cast<uint64_t>(result));
            return;
        case SYS_readv: case SYS_preadv: case SYS_preadv2:
            if (result > 0) mark_host_iov(reinterpret_cast<const iovec *>(r.rsi), r.rdx, static_cast<uint64_t>(result));
            return;
        case SYS_recvmsg:
            if (result > 0) {
                const auto *message = reinterpret_cast<const msghdr *>(r.rsi);
                mark_host_iov(message->msg_iov, message->msg_iovlen, static_cast<uint64_t>(result));
            }
            return;
        // Calls that only read user memory.
        case SYS_write: case SYS_pwrite64: case SYS_writev: case SYS_pwritev: case SYS_pwritev2:
        case SYS_sendto: case SYS_sendmsg:
            return;
        // Calls whose buffers sit behind a structure: mmsghdr arrays, SQEs, remote iovecs, pipes, an
        // ioctl's argument block.
        case SYS_recvmmsg: case SYS_io_uring_enter: case SYS_process_vm_readv: case SYS_splice:
        case SYS_vmsplice: case SYS_tee: case SYS_ioctl:
            wlog.host_all = true;
            ++wlog.host_all_marks;
            return;
        default:
            for (uint64_t arg : {r.rdi, r.rsi, r.rdx, r.r10, r.r8, r.r9})
                if (in_write_log(arg)) { wlog.host_all = true; ++wlog.host_all_marks; return; }
            return;
    }
}

long raw_syscall(long n, long a, long b, long c, long d, long e, long f) {
    long r;
    register long r10 asm("r10") = d, r8 asm("r8") = e, r9 asm("r9") = f;
    asm volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                 : "rcx", "r11", "memory");
    return r;
}

struct clone_block { uint64_t gpr[16]; uint64_t rip; uint64_t rflags; volatile int taken; };
struct clone3_args { uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls; }; // linux/sched.h's head
clone_block pending_clone;
extern "C" long kvm_clone_trampoline(long nr, clone_block *block);
asm(R"(
    .text
    .p2align 4
    .globl kvm_clone_trampoline
    .type kvm_clone_trampoline, @function
kvm_clone_trampoline:
    pushq %rbx
    pushq %rbp
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rdi, %rax
    movq %rsi, %r11
    movq 56(%r11), %rdi
    movq 48(%r11), %rsi
    movq 16(%r11), %rdx
    movq 80(%r11), %r10
    movq 64(%r11), %r8
    movq 72(%r11), %r9
    movq 24(%r11), %rbx
    movq 40(%r11), %rbp
    movq 96(%r11), %r12
    movq 104(%r11), %r13
    movq 112(%r11), %r14
    movq 120(%r11), %r15
    syscall
    testq %rax, %rax
    jz 1f
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbp
    popq %rbx
    ret
1:  /* the child, on the stack clone gave it: the guest's state, then its return point */
    leaq pending_clone_ref(%rip), %r11
    movq (%r11), %r11
    movq 128(%r11), %rcx
    movq 136(%r11), %rax
    leaq -128(%rsp), %rsp /* a stack-0 child runs on the guest's RSP: step over its red zone */
    pushq %rax
    popfq
    leaq 128(%rsp), %rsp
    xorl %eax, %eax
    lock incl 144(%r11)
    jmpq *%rcx
    .size kvm_clone_trampoline, . - kvm_clone_trampoline
)");
extern "C" { clone_block *pending_clone_ref = &pending_clone; }
std::atomic_flag clone_lock = ATOMIC_FLAG_INIT;

void report_guest_abort(const kvm_regs &r) {
    const uint64_t g[16] = {r.rax, r.rcx, r.rdx, r.rbx, r.rsp, r.rbp, r.rsi, r.rdi, r.r8, r.r9, r.r10, r.r11, r.r12, r.r13, r.r14, r.r15};
    std::fprintf(stderr, "[kvm] an abort inside the VM (thread %ld); its frames:\n", (long)syscall(SYS_gettid));
    // SYSCALL left the caller's return point in RCX and RSP untouched.
    sysv_unwind::walk(r.rcx, g, true, [](uint64_t pc, void *) noexcept {
        Dl_info info{};
        const bool named = dladdr(reinterpret_cast<void *>(pc), &info) && info.dli_sname;
        std::fprintf(stderr, "[kvm]   %llx %s+%#llx\n", (unsigned long long)pc, named ? info.dli_sname : "?",
                     (unsigned long long)(named ? pc - reinterpret_cast<uintptr_t>(info.dli_saddr) : 0));
        return pc == reinterpret_cast<uint64_t>(&kvm_payload_return); // (the entry: the last)
    }, nullptr);
}

void forward_syscall(kvm_regs &r) {
    const long nr = static_cast<long>(r.rax);
    ++state.exits.forwarded_syscalls;
    if (nr >= 0 && static_cast<size_t>(nr) < state.syscalls.size()) ++state.syscalls[nr];
    switch (nr) {
        case SYS_fork: case SYS_vfork:
            r.rax = static_cast<uint64_t>(-ENOSYS);
            return;
        case SYS_arch_prctl:
            if (r.rdi == 0x1002 /* ARCH_SET_FS */) { r.rax = static_cast<uint64_t>(-EPERM); return; }
            break;
        case SYS_clone: case SYS_clone3: {
            // A clone without CLONE_VM is a fork: glibc's fork() is clone(SIGCHLD|...),
            // not SYS_fork.
            // clone3's size first, as the kernel checks it, CLONE_ARGS_SIZE_VER0, before reading
            // the structure.
            if (nr == SYS_clone3 && r.rsi < sizeof(clone3_args)) { r.rax = static_cast<uint64_t>(-EINVAL); return; }
            const uint64_t flags = nr == SYS_clone ? r.rdi : reinterpret_cast<const clone3_args *>(r.rdi)->flags;
            if (!(flags & CLONE_VM)) { r.rax = static_cast<uint64_t>(-ENOSYS); return; }
            if (nr == SYS_clone3 && !reinterpret_cast<const clone3_args *>(r.rdi)->stack) { r.rax = static_cast<uint64_t>(-ENOSYS); return; }
            if (nr == SYS_clone && !r.rsi) r.rsi = r.rsp;
            while (clone_lock.test_and_set(std::memory_order_acquire)) sched_yield();
            const uint64_t g[16] = {r.rax, r.rcx, r.rdx, r.rbx, r.rsp, r.rbp, r.rsi, r.rdi,
                                    r.r8, r.r9, r.r10, r.r11, r.r12, r.r13, r.r14, r.r15};
            std::memcpy(pending_clone.gpr, g, sizeof g);
            pending_clone.rip = r.rcx; // SYSCALL put the return point in RCX
            pending_clone.rflags = r.r11; // and RFLAGS in R11
            pending_clone.taken = 0;
            const long result = kvm_clone_trampoline(nr, &pending_clone);
            if (result > 0) while (!__atomic_load_n(&pending_clone.taken, __ATOMIC_ACQUIRE)) sched_yield();
            clone_lock.clear(std::memory_order_release);
            r.rax = static_cast<uint64_t>(result);
            return;
        }
        default: break;
    }
    // An abort inside the VM (glibc's raise): where it came from, before the process ends.
    if ((nr == SYS_tgkill && r.rdx == SIGABRT) || (nr == SYS_kill && r.rsi == SIGABRT)) report_guest_abort(r);
    const long result = raw_syscall(nr, static_cast<long>(r.rdi), static_cast<long>(r.rsi),
        static_cast<long>(r.rdx), static_cast<long>(r.r10), static_cast<long>(r.r8), static_cast<long>(r.r9));
#if EMUSYNE_TEST_ENV
    if (switches.syscall_trace) std::fprintf(stderr, "[kvm-sys] VP %u nr %ld (%llx %llx %llx) from %llx -> %ld\n", vp_index(), nr, (unsigned long long)r.rdi,
                            (unsigned long long)r.rsi, (unsigned long long)r.rdx, (unsigned long long)r.rcx, result);
#endif
    note_forwarded_writes(nr, r, result);
    r.rax = static_cast<uint64_t>(result);
}

bool in_code_pool(uint64_t pc, void *) noexcept { return code_memory::contains(pc, 1); }
void kick_vcpu();
void record_sample() {
    const auto &r = state.run->s.regs.regs;
    const uint64_t g[16] = {r.rax, r.rcx, r.rdx, r.rbx, r.rsp, r.rbp, r.rsi, r.rdi,
                            r.r8, r.r9, r.r10, r.r11, r.r12, r.r13, r.r14, r.r15};
    ++profiler.samples;
    timespec now{};
    clock_gettime(CLOCK_REALTIME, &now);
    std::fprintf(profiler.file, "%llu,%llx", (unsigned long long)now.tv_sec * 1000000000ull + now.tv_nsec,
                 (unsigned long long)r.rip);
    struct chain { uint64_t pcs[12]; unsigned count; } frames{{}, 0};
    // SYSCALL left the caller's return point in RCX and RSP untouched.
    const auto stub = reinterpret_cast<uint64_t>(&kvm_syscall);
    const bool in_syscall = r.rip >= stub && r.rip < stub + 32;
    if (in_syscall) std::fprintf(profiler.file, ",%llx", (unsigned long long)r.rcx);
    if (!code_memory::contains(r.rip, 1)) {
        sysv_unwind::walk(in_syscall ? r.rcx : r.rip, g, in_syscall, [](uint64_t pc, void *opaque) noexcept {
            auto &c = *static_cast<chain *>(opaque);
            if (c.count < 12) c.pcs[c.count++] = pc;
            return code_memory::contains(pc, 1) || c.count == 12;
        }, &frames);
    }
    for (unsigned n = 1; n < frames.count; ++n) std::fprintf(profiler.file, ",%llx", (unsigned long long)frames.pcs[n]);
    std::fputc('\n', profiler.file);
}

void *profiler_thread(void *) {
    if (const char *delay = std::getenv("KVM_PROFILE_DELAY_S")) {
        const timespec wait{static_cast<time_t>(std::strtoul(delay, nullptr, 10)), 0};
        clock_nanosleep(CLOCK_MONOTONIC, 0, &wait, nullptr);
    }
    timespec t{static_cast<time_t>(profiler.period_ns / 1000000000), static_cast<long>(profiler.period_ns % 1000000000)};
    while (!profiler.stop) {
        clock_nanosleep(CLOCK_MONOTONIC, 0, &t, nullptr);
        if (!state.running) continue;
        __atomic_store_n(&profiler.pending, 1, __ATOMIC_RELEASE);
        kick_vcpu();
    }
    return nullptr;
}

void apic_configure() {
    wrmsr(msr_x2apic_svr, 0x100 | apic_spurious_vector); // software-enabled
    wrmsr(msr_x2apic_lvt_timer, apic_timer_vector | (2u << 17)); // TSC-deadline, unmasked
    my_apic().configured = true;
}

inline void end_of_interrupt() {
    flush_line &line = kvm_flush_lines[vp_index()];
    if (line.eoi_enabled) {
        bool skipped;
        asm volatile("btrl $0, %0; setc %1" : "+m"(line.eoi_flag), "=q"(skipped)::"memory");
        if (skipped) { ++apic.stats.pv_eoi_skips; return; }
    }
    wrmsr(msr_x2apic_eoi, 0);
}

// Around a hlt, interrupts off: from the first to the second this VP uses no translation another VP's edit may change
// (its stacks and the runtime's own data keep theirs). The mark and the generation are written and read in opposite
// orders here and by the editor (remote_invalidate), so one of the two sees the other's.
inline void sleep_translations() {
    if (many_vps.load(std::memory_order_relaxed)) vp_slots[vp_index()].sleeps_at_hlt.store(true, std::memory_order_seq_cst);
}
inline void wake_translations() {
    if (!many_vps.load(std::memory_order_relaxed)) return;
    vp_slot &s = vp_slots[vp_index()];
    if (!s.sleeps_at_hlt.load(std::memory_order_relaxed)) return;
    s.sleeps_at_hlt.store(false, std::memory_order_seq_cst);
    flush_line &line = kvm_flush_lines[vp_index()];
    if (!line.behind()) return;
    const uint64_t generation = kvm_tables_generation.load(std::memory_order_seq_cst);
    reload_cr3();
    line.seen.store(generation, std::memory_order_seq_cst);
}

bool resident_timer_interrupt(fault_context &context) {
    wake_translations();
    end_of_interrupt();
    ++apic.stats.interrupts;
    vp_apic_state &a = my_apic();
    const bool nap = a.nap_until && a.armed == a.nap_until;
    a.armed = 0;
    if (nap || !apic.handler) return true;
    if (many_vps.load(std::memory_order_relaxed)) {
        // Early (the deadline since put later), or no longer wanted.
        if (!a.wanted) { ++apic.stats.unwanted_fires; return true; }
        if (__rdtsc() < a.wanted) {
            ++apic.stats.early_fires;
            a.armed = a.wanted;
            wrmsr(msr_tsc_deadline, a.wanted);
            return true;
        }
        a.wanted = 0;
    }
    a.nap_until = 0;
    const timer_registers registers{&context};
    const uint64_t next = apic.handler(apic.opaque, context.pc, __rdtsc(), registers);
    if (next) resident_schedule_service_timer(next);
    return true;
}

bool resident_wake_interrupt(fault_context &context) {
    wake_translations();
    end_of_interrupt();
    ++apic.stats.wakes;
    // A kick sent this way (vp_kick): taken here, as the run loop takes one at a stop. No edit of the tables is under way
    // on this VP: its lock keeps interrupts off.
    if (apic.kick_handler && many_vps.load(std::memory_order_relaxed) &&
        vp_slots[vp_index()].kick_pending.exchange(false, std::memory_order_acq_rel)) {
        ++apic.stats.kicks_in_vm;
        const timer_registers registers{&context};
        (void)apic.kick_handler(apic.kick_opaque, context.pc, __rdtsc(), registers);
    }
    if (!apic.wake_handler) return true;
    const timer_registers registers{&context};
    const uint64_t next = apic.wake_handler(apic.wake_opaque, context.pc, __rdtsc(), registers);
    if (next) {
        my_apic().nap_until = 0;
        resident_schedule_service_timer(next);
    }
    return true;
}

struct payload { int (*fn)(void *); void *arg; };
int resident_payload(void *opaque) {
    const auto &p = *static_cast<payload *>(opaque);
    if ((apic.handler || apic.wake_handler || apic.kick_handler) && !my_apic().configured) apic_configure();
    return p.fn(p.arg);
}

void gate(unsigned vector, void (*handler)(), uint8_t ist) {
    const auto h = reinterpret_cast<uint64_t>(handler);
    auto *idt = reinterpret_cast<uint64_t *>(state.arena + 0x1000);
    idt[2 * vector] = (h & 0xffff) | (0x08ull << 16) | (uint64_t(ist) << 32) | (0x8eull << 40) |
                      (((h >> 16) & 0xffff) << 48);
    idt[2 * vector + 1] = h >> 32;
}

void segment(kvm_segment &s, uint16_t selector, bool code, uint64_t base) {
    s = {};
    s.base = base; s.limit = 0xffffffff; s.selector = selector; s.present = 1; s.s = 1; s.g = 1;
    if (code) { s.type = 0xb; s.l = 1; } else { s.type = 0x3; s.db = 1; }
}

void report_context(const host_memory::x86_64_fault_context &c) {
    Dl_info info{};
    const bool named = dladdr(reinterpret_cast<void *>(c.pc), &info) && info.dli_sname;
    std::fprintf(stderr, "[kvm] unhandled resident fault: pc=%llx (%s+%#llx) error=%llx address=%llx flags=%llx\n",
                 (unsigned long long)c.pc, named ? info.dli_sname : "?",
                 (unsigned long long)(named ? c.pc - reinterpret_cast<uintptr_t>(info.dli_saddr) : 0),
                 (unsigned long long)c.error, (unsigned long long)c.address, (unsigned long long)c.flags);
    static const char *names[16] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
    for (unsigned n = 0; n < 16; ++n)
        std::fprintf(stderr, "%s%s=%llx", n % 8 ? " " : "[kvm]   ", names[n], (unsigned long long)c.gpr[n]),
        n % 8 == 7 ? (void)std::fputc('\n', stderr) : (void)0;
}

void dump_vcpu(const char *why) {
    kvm_regs r{}; kvm_sregs s{};
    const unsigned vp = vp_index();
    const int fd = vp ? vp_slots[vp].fd : state.vcpu;
    ioctl(fd, KVM_GET_REGS, &r);
    ioctl(fd, KVM_GET_SREGS, &s);
    std::fprintf(stderr, "[kvm] VP %u %s: rip=%llx rsp=%llx rax=%llx rcx=%llx rdx=%llx rdi=%llx rsi=%llx cr2=%llx\n",
                 vp, why, r.rip, r.rsp, r.rax, r.rcx, r.rdx, r.rdi, r.rsi, s.cr2);
}
} // namespace

// XSAVEC's compacted layout of components 5-7 (CPUID 0Dh: subleaf 1 for XSAVEC, 5-7 for each one's size and
// whether it starts on 64 bytes), in kvm_extended_parts.
static bool lay_out_extended_state() {
    unsigned a, b, c, d;
    __cpuid_count(0xd, 1, a, b, c, d);
    if (!(a & 2)) return false;
    uint32_t at = 576;
    for (unsigned n = 0; n < 3; ++n) {
        __cpuid_count(0xd, 5 + n, a, b, c, d);
        if (c & 2) at = (at + 63) & ~63u;
        kvm_extended_parts[n][0] = at;
        kvm_extended_parts[n][1] = a;
        at += a;
    }
    return at <= kvm_extended_holder::area_bytes;
}

namespace {
bool deliver_fault(fault_context &context) {
    bool &in_fault = vp_in_fault[vp_index()];
    if (in_fault) return false;
    in_fault = true;
    const bool handled = state.fault && state.fault(state.fault_opaque, context);
    in_fault = false;
    return handled;
}

// The 4 KB entry mapping va, read only (no table made, no large page split); null where there is none.
uint64_t *existing_leaf(uint64_t va) {
    uint64_t *table = state.root;
    for (int level = 3; level > 0; --level) {
        const uint64_t entry = table[(va >> (12 + 9 * level)) & 511];
        if (!(entry & pte_present) || (level < 3 && (entry & pte_large))) return nullptr;
        table = table_at(entry & pte_address);
    }
    return &table[(va >> 12) & 511];
}
// Whether a write fault met a translation older than the tables (with several VPs: a right given since, which this
// VP's TLB had not seen): its entry writable now.
bool stale_write_fault(uint64_t address) {
    uint64_t *table = state.root;
    for (int level = 3; level >= 0; --level) {
        const uint64_t entry = table[(address >> (12 + 9 * level)) & 511];
        if (!(entry & pte_present) || !(entry & pte_writable)) return false;
        if (level == 0 || (level < 3 && (entry & pte_large))) return true;
        table = table_at(entry & pte_address);
    }
    return false;
}

// The FPU guard's store: the fault handler's, as #NM.
bool fpu_guard_fault(void *, uint64_t, fault_context &context) {
    context.error = fault_context::fpu_guard;
    return deliver_fault(context);
}
} // namespace

// A guard page's handler runs in C on IST1, where a fault's delivery begins at the top each time: one of the handler's own (memory a
// host thread mapped since, a translation older than the tables) went over the handler's frames and the context it was given. The
// top is this much lower while a handler runs (each stack holds 244 KB or more). Just Cause 2 on a Steam Deck: the native code's
// guard, looking its block up under the engine's lock, went on with another fault's return address for its registers.
constexpr uint64_t handler_frames = 64ull << 10;
class lowered_ist1 {
    uint8_t *const slot;
    uint64_t top{};
    void put(uint64_t value) {
        std::memcpy(slot, &value, sizeof value);
        asm volatile("" ::: "memory");
    }

public:
    lowered_ist1() : slot((vp_index() ? vp_slots[vp_index()].block : state.arena + 0x2000) + 36) {
        std::memcpy(&top, slot, sizeof top);
        put(top - handler_frames);
    }
    ~lowered_ist1() { put(top); }
    lowered_ist1(const lowered_ist1 &) = delete;
    lowered_ist1 &operator=(const lowered_ist1 &) = delete;
};

// The entry's frame is a kvm_fault_context's context part, its AVX-512 area below it (kvm_entry.S).
extern "C" bool kvm_resident_page_fault(host_memory::x86_64_fault_context *frame) {
    fault_context *context = static_cast<fault_context *>(frame);
    if (context->error == fault_context::timer_interrupt) return resident_timer_interrupt(*context);
    if (context->error == fault_context::wake_interrupt) return resident_wake_interrupt(*context);
    // Several VPs: a write to this VP's guard page, or one that met a translation older than the tables (a write to a
    // present page: one not present yet is filled as any other).
    if (many_vps.load(std::memory_order_relaxed) && context->error < 0x10000 && (context->error & 3) == 3) {
        for (vp_guard &g : vp_guards[vp_index()])
            if (g.page && context->address - g.page < page) {
                if (!g.armed) { invlpg(g.page); return true; } // opened since: its translation was older
                ++vp_counts.guard_faults;
                const lowered_ist1 own;
                return g.handler && g.handler(g.opaque, context->address, *context);
            }
        if (stale_write_fault(context->address)) {
            invlpg(context->address);
            return true;
        }
    }
    // A #PF write to an armed guard page.
    guard_state *hit = nullptr;
    if (context->error < 0x10000 && (context->error & 2))
        for (guard_state &g : guards)
            if (g.armed && g.handler && context->address - g.page < page) { hit = &g; break; }
    // Released while armed: it opens, and the store runs again (a late open, not a fault).
    if (hit && !hit->wanted) {
        tables_guard busy;
        if (uint64_t *leaf = leaf_for(hit->page, false)) *leaf |= pte_writable;
        hit->armed = false;
        ++hit->late_opens;
        invlpg(hit->page);
        return true;
    }
    state.faults++;
    if (hit) {
        ++hit->hits;
        const lowered_ist1 own;
        return hit->handler(hit->opaque, context->address, *context);
    }
    return deliver_fault(*context);
}

bool available() {
    // RDFSBASE: user-space FSGSBASE, Linux 5.9+.
    if (!(getauxval(AT_HWCAP2) & 2 /* HWCAP2_FSGSBASE */)) return false;
    const int fd = open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (fd < 0) return false;
    const bool ok = ioctl(fd, KVM_GET_API_VERSION, 0) == KVM_API_VERSION;
    close(fd);
    return ok;
}

bool resident() {
    uint16_t cs;
    asm volatile("mov %%cs, %0" : "=r"(cs));
    return (cs & 3) == 0;
}

bool fsgsbase() { return false; } // FS is glibc TLS here

bool claim_low_va() {
    constexpr uintptr_t lo = 0x10000, hi = uintptr_t{64} << 30;
    void *got = mmap(reinterpret_cast<void *>(lo), hi - lo, PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (got == MAP_FAILED) return false;
    if (got != reinterpret_cast<void *>(lo)) { munmap(got, hi - lo); return false; }
    return true;
}

bool set_shared_pages_out(bool) { return true; }

bool add_memory(void *pointer, size_t bytes, bool writable, bool executable) {
    tables_guard busy;
    const auto address = reinterpret_cast<uintptr_t>(pointer);
    if (!bytes || address >= (uintptr_t{1} << 47)) return false;
    const uintptr_t lo = address & ~uintptr_t{page - 1}, hi = (address + bytes + page - 1) & ~uintptr_t{page - 1};
    bool all_given = true;
    for (uintptr_t at = lo; at < hi; at += page) if (!region_for(at)) { all_given = false; break; }
    if (all_given) {
        for (uintptr_t at = lo; at < hi; at += page) {
            uint64_t *leaf = leaf_for(at, false);
            if (!leaf) return false;
            *leaf = (*leaf & pte_address) | pte_present | (writable ? pte_writable : 0) | (executable ? 0 : pte_nx);
        }
        invalidate(lo, (hi - lo) / page);
        return true;
    }
    return give_uncovered(lo, hi, writable, executable);
}

bool add_module(const void *) { return true; }
bool add_object(void *pointer, size_t bytes, bool writable) { return add_memory(pointer, bytes, writable); }

bool attach_current_thread() {
    const pid_t tid = static_cast<pid_t>(syscall(SYS_gettid));
    if (state.owner && state.owner != tid) return false;
    state.owner = tid;
    return true;
}

bool add_lazy_region(void *address, size_t bytes, bool executable) { return add_memory(address, bytes, true, executable); }
uint32_t commit_memory(void *, size_t) { return 0; }

bool map_memory(uint64_t va, const void *backing, size_t bytes, bool writable) {
    tables_guard busy;
    if ((va | bytes) & (page - 1)) return false;
    const auto host = reinterpret_cast<uintptr_t>(backing);
    tlb_updates updates(va, bytes);
    const region *r = nullptr;
    const uint64_t flags = pte_present | (writable ? pte_writable : 0) | pte_nx;
    for (uint64_t address = va; address < va + bytes;) {
        uint64_t range_end;
        uint64_t *directory = directory_entry(address, true, range_end);
        if (!directory) return false;
        range_end = std::min(range_end, va + bytes);
        bool failed = false;
        uint64_t *leaves = leaf_table(*directory, true, failed);
        if (!leaves) return false;
        for (; address < range_end; address += page) {
            const uintptr_t at = host + (address - va);
            if (!r || at < r->hva || at - r->hva >= r->bytes) {
                r = region_for(at);
                if (!r || (writable && !r->writable)) return false;
            }
            uint64_t &entry = leaves[(address >> 12) & 511];
            const uint64_t value = (r->gpa + (at - r->hva)) | flags;
            if ((entry & ~pte_accessed_dirty) == value) continue;
            updates.replace(entry, value, address);
        }
    }
    ++state.mappings;
    return true;
}

bool protect_memory(uint64_t va, size_t bytes, bool readable, bool writable) {
    tables_guard busy;
    if ((va | bytes) & (page - 1)) return false;
    const auto protect_entry = [&](uint64_t entry) {
        const uint64_t keep = entry & (pte_address | pte_nx | pte_large);
        return readable ? keep | pte_present | (writable ? pte_writable : 0) : keep | pte_parked;
    };
    tlb_updates updates(va, bytes);
    for (uint64_t address = va; address < va + bytes;) {
        uint64_t range_end;
        uint64_t *directory = directory_entry(address, false, range_end);
        range_end = std::min(range_end, va + bytes);
        if (!directory) { address = range_end; continue; }
        if ((*directory & pte_large) && (*directory & (pte_present | pte_parked))) {
            const uint64_t value = protect_entry(*directory);
            if ((*directory & ~pte_accessed_dirty) == value) { address = range_end; continue; }
            if (!(address & (large_page - 1)) && range_end - address == large_page) {
                updates.replace(*directory, value, address);
                address = range_end;
                continue;
            }
        }
        bool failed = false;
        uint64_t *leaves = leaf_table(*directory, false, failed);
        if (failed) return false;
        if (!leaves) { address = range_end; continue; }
        for (; address < range_end; address += page) {
            uint64_t &entry = leaves[(address >> 12) & 511];
            if (!(entry & (pte_present | pte_parked))) continue;
            const uint64_t value = protect_entry(entry);
            if ((entry & ~pte_accessed_dirty) == value) continue;
            updates.replace(entry, value, address);
        }
    }
    return true;
}

bool unmap_memory(uint64_t va, size_t bytes) {
    tables_guard busy;
    if ((va | bytes) & (page - 1)) return false;
    tlb_updates updates(va, bytes);
    for (uint64_t address = va; address < va + bytes;) {
        uint64_t range_end;
        uint64_t *directory = directory_entry(address, false, range_end);
        range_end = std::min(range_end, va + bytes);
        if (!directory) { address = range_end; continue; }
        if ((*directory & pte_large) && !(address & (large_page - 1)) && range_end - address == large_page) {
            updates.replace(*directory, 0, address);
            address = range_end;
            continue;
        }
        bool failed = false;
        uint64_t *leaves = leaf_table(*directory, false, failed);
        if (failed) return false;
        if (!leaves) { address = range_end; continue; }
        for (; address < range_end; address += page) {
            uint64_t &entry = leaves[(address >> 12) & 511];
            if (entry) updates.replace(entry, 0, address);
        }
    }
    return true;
}

bool fill_memory(uint64_t address) {
    fill_request request{address};
    return call_host_service(fill_service, &request) == 0;
}

bool set_fault_handler(void *opaque, fault_handler handler) {
    state.fault = handler;
    state.fault_opaque = opaque;
    return true;
}

bool set_host_service(unsigned id, host_service_handler handler) {
    if (id >= state.services.size()) return false;
    state.services[id] = handler;
    return true;
}

int call_host_service(unsigned id, void *request) {
    if (id >= state.services.size() || !state.services[id].invoke) return -1;
    if (resident()) { ++state.exits.host_services; return kvm_host_call(id, request); }
    return state.services[id].invoke(state.services[id].opaque, request);
}

bool initialize() {
    if (state.initialized) return true;
    if (!(getauxval(AT_HWCAP2) & 2 /* HWCAP2_FSGSBASE */)) {
        std::fprintf(stderr, "[kvm] the kernel does not offer user-space FSGSBASE (Linux 5.9+)\n");
        return false;
    }
    state.kvm = open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (state.kvm < 0) return fail("open /dev/kvm");
    if (ioctl(state.kvm, KVM_GET_API_VERSION, 0) != KVM_API_VERSION) { std::fprintf(stderr, "[kvm] unexpected API version\n"); return false; }
    for (int cap : {KVM_CAP_SYNC_REGS, KVM_CAP_IRQCHIP, KVM_CAP_TSC_DEADLINE_TIMER, KVM_CAP_SIGNAL_MSI,
                    KVM_CAP_VCPU_ATTRIBUTES, KVM_CAP_GET_TSC_KHZ})
        if (ioctl(state.kvm, KVM_CHECK_EXTENSION, cap) <= 0) { std::fprintf(stderr, "[kvm] missing capability %d\n", cap); return false; }
    state.vm = ioctl(state.kvm, KVM_CREATE_VM, 0);
    if (state.vm < 0) return fail("KVM_CREATE_VM");
    if (ioctl(state.vm, KVM_CREATE_IRQCHIP, 0) < 0) return fail("KVM_CREATE_IRQCHIP"); // the in-kernel local APIC

    state.pool = kept_pool ? kept_pool : static_cast<uint8_t *>(mmap(nullptr, pool_bytes, PROT_READ | PROT_WRITE,
                                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0));
    state.arena = kept_arena ? kept_arena : static_cast<uint8_t *>(mmap(nullptr, arena_bytes, PROT_READ | PROT_WRITE,
                                              MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0));
    state.stack = kept_stack ? kept_stack : static_cast<uint8_t *>(mmap(nullptr, stack_bytes, PROT_READ | PROT_WRITE,
                                              MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
    if (state.pool == MAP_FAILED || state.arena == MAP_FAILED || state.stack == MAP_FAILED) return fail("mmap");
    if (!add_slot(reinterpret_cast<uintptr_t>(state.pool), pool_bytes, pool_physical) ||
        !insert_region(reinterpret_cast<uintptr_t>(state.pool), pool_bytes, pool_physical, true)) return false;
    const uint64_t root_physical = table_alloc();
    state.root = table_at(root_physical);
    for (size_t off = 0; off < pool_bytes; off += page)
        *leaf_for(reinterpret_cast<uintptr_t>(state.pool) + off, true) = (pool_physical + off) | pte_present | pte_writable | pte_nx;
    if (!give_range(reinterpret_cast<uintptr_t>(state.arena), arena_bytes, true, false) ||
        !give_range(reinterpret_cast<uintptr_t>(state.stack), stack_bytes, true, false)) return false;

    // XCR0 only where the CPU and kernel have XSAVE (CPUID.1:ECX.OSXSAVE): XGETBV faults without it. A CPU without
    // AVX's state takes the _sse entries; without XSAVE the VM gets neither CR4.OSXSAVE nor an XCR0.
    unsigned c1a, c1b, c1c, c1d;
    __cpuid(1, c1a, c1b, c1c, c1d);
    const bool host_xsave = (c1c >> 27) & 1;
    uint64_t host_xcr0 = 0;
    if (host_xsave) {
        uint32_t lo, hi;
        asm volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
        host_xcr0 = (uint64_t(hi) << 32) | lo;
    }
    kvm_avx = (host_xcr0 & 6) == 6; // SSE and AVX state
    // The fault entry saves FXSAVE's state and the YMM upper halves, and on a host whose XCR0 enables AVX-512's
    // (opmask, ZMM_Hi256, Hi16_ZMM) that too (kvm_extended_state). AMX's tile state and APX's registers it does
    // not save: refused, rather than corrupted silently in a function a fault interrupts.
    constexpr uint64_t avx512_state = 7ull << 5, unsaved_state = 7ull << 17;
    if (host_xcr0 & unsaved_state) {
        std::fprintf(stderr, "[kvm] this host's XCR0 (%llx) enables AMX/APX state the resident fault path does not save "
                             "yet: the KVM runtime is not available here\n",
                     (unsigned long long)host_xcr0);
        return false;
    }
    kvm_extended_state = false;
    if (host_xcr0 & avx512_state) {
        if ((host_xcr0 & avx512_state) != avx512_state || !lay_out_extended_state()) {
            std::fprintf(stderr, "[kvm] this host's XCR0 (%llx) enables AVX-512 state without XSAVEC or all of its "
                                 "parts: the KVM runtime is not available here\n",
                         (unsigned long long)host_xcr0);
            return false;
        }
        kvm_extended_state = true;
    }
    const bool extended = kvm_extended_state, avx = kvm_avx;
    // The extended entries put the context at a 64-byte boundary, the AVX-512 area under it: each IST stack's top
    // sits 48 bytes (the hardware's frame and the error word) and the context's 928 above one.
    const uintptr_t ist_lift = extended ? 48 : 0;

    // GDT: null, 64-bit code 0x08, data 0x10, TSS 0x18.
    auto put = [](size_t offset, uint64_t value) { std::memcpy(state.arena + offset, &value, sizeof value); };
    put(8, 0x00af9b000000ffffull); put(16, 0x00cf93000000ffffull);
    const auto tss = reinterpret_cast<uintptr_t>(state.arena + 0x2000);
    put(24, 103 | ((tss & 0xffffff) << 16) | (0x89ull << 40) | ((tss & 0xff000000ull) << 32));
    put(32, tss >> 32);
    put(0x2000 + 36, reinterpret_cast<uintptr_t>(state.arena + 0x40000) - ist_lift); // IST1
    put(0x2000 + 44, reinterpret_cast<uintptr_t>(state.arena + 0x140000) - ist_lift); // IST2
    const uint16_t no_io_bitmap = 104;
    std::memcpy(state.arena + 0x2000 + 102, &no_io_bitmap, sizeof no_io_bitmap);
    for (unsigned v = 0; v < 256; ++v) gate(v, &kvm_unhandled, 1);
    // The entries for the host's state: AVX-512's too (extended), the YMM upper halves (plain), or no AVX (_sse).
    const auto pick = [&](void (*with_avx512)(), void (*plain)(), void (*sse)()) {
        return extended ? with_avx512 : avx ? plain : sse;
    };
    gate(0, pick(&kvm_divide_error_extended, &kvm_divide_error, &kvm_divide_error_sse), 1);
    gate(1, pick(&kvm_debug_trap_extended, &kvm_debug_trap, &kvm_debug_trap_sse), 1);
    gate(13, pick(&kvm_general_protection_extended, &kvm_general_protection, &kvm_general_protection_sse), 1);
    gate(14, pick(&kvm_page_fault_extended, &kvm_page_fault, &kvm_page_fault_sse), 1);
    gate(16, pick(&kvm_x87_error_extended, &kvm_x87_error, &kvm_x87_error_sse), 1);
    gate(19, pick(&kvm_simd_error_extended, &kvm_simd_error, &kvm_simd_error_sse), 1);
    gate(7, pick(&kvm_device_not_available_extended, &kvm_device_not_available, &kvm_device_not_available_sse), 1);
    gate(apic_timer_vector, pick(&kvm_timer_interrupt_extended, &kvm_timer_interrupt, &kvm_timer_interrupt_sse), 2);
    gate(apic_wake_vector, pick(&kvm_wake_interrupt_extended, &kvm_wake_interrupt, &kvm_wake_interrupt_sse), 2);
    gate(apic_flush_vector, &kvm_flush_interrupt, 2);
    gate(apic_spurious_vector, &kvm_spurious_interrupt, 2);

    state.vcpu = ioctl(state.vm, KVM_CREATE_VCPU, 0);
    if (state.vcpu < 0) return fail("KVM_CREATE_VCPU");
    state.run_bytes = static_cast<size_t>(ioctl(state.kvm, KVM_GET_VCPU_MMAP_SIZE, 0));
    state.run = static_cast<kvm_run *>(mmap(nullptr, state.run_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, state.vcpu, 0));
    if (state.run == MAP_FAILED) return fail("mmap kvm_run");
    // Every CPUID feature KVM offers: the process's ifuncs chose AVX2 paths on the host.
    struct { kvm_cpuid2 header; kvm_cpuid_entry2 entries[256]; } cpuid{};
    cpuid.header.nent = 256;
    if (ioctl(state.kvm, KVM_GET_SUPPORTED_CPUID, &cpuid) < 0) return fail("KVM_GET_SUPPORTED_CPUID");
    // TSC-deadline mode: older kernels leave CPUID.1:ECX[24] out of the supported list, and
    // without it the LVT drops the mode.
    for (uint32_t i = 0; i < cpuid.header.nent; ++i)
        if (cpuid.entries[i].function == 1) cpuid.entries[i].ecx |= 1u << 24;
    if (ioctl(state.vcpu, KVM_SET_CPUID2, &cpuid) < 0) return fail("KVM_SET_CPUID2");
    // The guest TSC is the host's, offset 0: the vDSO's clock and the board's counter use it.
    uint64_t zero = 0;
    kvm_device_attr tsc{0, KVM_VCPU_TSC_CTRL, KVM_VCPU_TSC_OFFSET, reinterpret_cast<uint64_t>(&zero)};
    if (ioctl(state.vcpu, KVM_SET_DEVICE_ATTR, &tsc) < 0) return fail("KVM_VCPU_TSC_OFFSET");
    const int khz = ioctl(state.vcpu, KVM_GET_TSC_KHZ, 0);
    if (khz <= 0) return fail("KVM_GET_TSC_KHZ");
    state.tsc_hz = static_cast<uint64_t>(khz) * 1000;

    kvm_sregs sregs{};
    if (ioctl(state.vcpu, KVM_GET_SREGS, &sregs) < 0) return fail("KVM_GET_SREGS");
    segment(sregs.cs, 0x08, true, 0);
    segment(sregs.ds, 0x10, false, 0);
    sregs.es = sregs.ss = sregs.ds;
    segment(sregs.fs, 0x10, false, 0);
    segment(sregs.gs, 0x10, false, 0);
    sregs.tr = {};
    sregs.tr.base = tss; sregs.tr.limit = 103; sregs.tr.selector = 0x18; sregs.tr.type = 0xb; sregs.tr.present = 1;
    sregs.gdt.base = reinterpret_cast<uintptr_t>(state.arena);
    sregs.gdt.limit = static_cast<uint16_t>(tss_selector(max_vps) - 1); // every VP's TSS (0x18 + 16 * VP)
    sregs.idt.base = reinterpret_cast<uintptr_t>(state.arena + 0x1000); sregs.idt.limit = 4095;
    sregs.cr3 = root_physical;
    sregs.cr4 = 0x20 | 0x200 | 0x400 | 0x10000 | (host_xsave ? 0x40000 : 0); // PAE OSFXSR OSXMMEXCPT FSGSBASE OSXSAVE
    sregs.cr0 = 0x80050033; // PG WP NE ET MP PE
    sregs.efer = 0x1 | 0x100 | 0x400 | 0x800; // SCE LME LMA NXE
    if (ioctl(state.vcpu, KVM_SET_SREGS, &sregs) < 0) return fail("KVM_SET_SREGS");
    if (host_xsave) {
        kvm_xcrs xcrs{};
        xcrs.nr_xcrs = 1; xcrs.xcrs[0].xcr = 0; xcrs.xcrs[0].value = host_xcr0;
        if (ioctl(state.vcpu, KVM_SET_XCRS, &xcrs) < 0) return fail("KVM_SET_XCRS");
    }
    struct { kvm_msrs header; kvm_msr_entry entries[4]; } msrs{};
    msrs.header.nmsrs = 4;
    msrs.entries[0] = {0xC0000082, 0, reinterpret_cast<uint64_t>(&kvm_syscall)}; // LSTAR
    msrs.entries[1] = {0xC0000081, 0, (0x10ull << 48) | (0x08ull << 32)}; // STAR
    msrs.entries[2] = {0xC0000084, 0, 0}; // SFMASK
    msrs.entries[3] = {msr_apic_base, 0, 0xFEE00000ull | 0x100 | 0x800 | 0x400}; // BSP, enabled, x2APIC
    if (ioctl(state.vcpu, KVM_SET_MSRS, &msrs) != 4) return fail("KVM_SET_MSRS");
    // The VPs after the first are made as this one (make_vp).
    vp_made_as.sregs = sregs;
    std::memcpy(&vp_made_as.cpuid, &cpuid, sizeof cpuid);
    vp_made_as.xsave = host_xsave;
    vp_made_as.xcr0 = host_xcr0;
    vp_made_as.ist_lift = ist_lift;
    vp_slots[0].fd = state.vcpu;
    vp_slots[0].run = state.run;
    process_id = getpid();
    switches.flush_from_host = test_env("KVM_FLUSH_FROM_HOST") != nullptr;
    switches.flush_by_stop = test_env("KVM_FLUSH_BY_STOP") != nullptr;
    switches.exact_timers = test_env("KVM_EXACT_TIMERS") != nullptr;
    switches.syscall_trace = test_env("KVM_SYSCALL_TRACE") != nullptr;
    switches.all_windows = test_env("KVM_WINDOW_FLUSHES") && test_env("KVM_WINDOW_FLUSHES")[0] == '0';

    if (!set_host_service(fill_service, {nullptr, sizeof(fill_request), &host_fill}) ||
        !set_host_service(commit_service, {nullptr, 0, &host_commit}) ||
        !set_host_service(host_function_service, {nullptr, sizeof(host_function_request), &host_function})) return false;
    // glibc's heap grows and shrinks by brk around frees.
    mallopt(M_TOP_PAD, 64 << 20);
    mallopt(M_TRIM_THRESHOLD, 1 << 30);
    wakes_open = true;
    ++vm_generation;
    state.initialized = true;
    std::fprintf(stderr, "[kvm] initialized resident runtime: TSC %.3f GHz, guest TSC = host TSC\n", state.tsc_hz / 1e9);
    return true;
}

static bool install_kick();
namespace {
// The calling thread's slot: its VP's, or for a host thread outside the VM one of its own (vp_sleep's).
vp_slot &own_slot() {
    if (tl_vp != ~0u) return vp_slots[tl_vp];
    static thread_local vp_slot host_thread_slot;
    return host_thread_slot;
}

// A VP stopped wherever it runs (a handler with interrupts off included): the kick signal to its thread, whose KVM_RUN
// returns (a signal that comes outside it is held for it).
void stop_vp(unsigned vp) {
    syscall(SYS_tgkill, process_id, vp_slots[vp].tid, SIGRTMIN + kick_signal_offset);
}

std::atomic<bool> guest_abandoned{};
char abandon_reason[384];
std::atomic<unsigned> runs_inside{}; // threads between the start of a run and its end
// Every VP's thread in a run asked to end it: the kick signal, which ends its KVM_RUN (a halted one's too) or waits for its next,
// and a wake where it sleeps outside the VM. Each looks at guest_abandoned before it enters again.
std::mutex asking; // none is asked as the slots go (shutdown)
void ask_all_out() {
    const std::lock_guard alone(asking);
    if (!state.initialized || !install_kick()) return; // (without its handler the signal would end the process)
    for (unsigned v = 0; v != max_vps; ++v) {
        if (!vp_slots[v].inside.load(std::memory_order_seq_cst)) continue;
        stop_vp(v);
        vp_wake(v);
    }
}
// The guest is left mid-run, by one VP that cannot go on or from outside: no other goes on either.
void note_abandoned(const char *reason) {
    static std::atomic<bool> noted{};
    if (noted.exchange(true)) return;
    std::snprintf(abandon_reason, sizeof abandon_reason, "%s", reason);
    guest_abandoned.store(true, std::memory_order_seq_cst);
    ask_all_out();
}

// Whether a VP may still use a translation older than the tables' `generation`: it runs, awake, and has not entered since.
bool holds_older(unsigned vp, uint64_t generation) {
    const vp_slot &s = vp_slots[vp];
    return s.running.load(std::memory_order_seq_cst) && kvm_flush_lines[vp].seen.load(std::memory_order_seq_cst) < generation &&
           !s.sleeps_at_hlt.load(std::memory_order_seq_cst);
}

// The VP goes on through kvm_flush_resume: an IRETQ frame (its RIP, CS, RFLAGS, RSP and SS) in a slot of its own, never on the
// stack it was stopped on, and interrupts off until its CR3 is reloaded (an interrupt taken at the entry would run on the old
// translations). One stopped inside the stub keeps the frame it has there, and flushes again where it had already.
void redirect_through_flush(kvm_run &run, unsigned vp) {
    kvm_regs &r = run.s.regs.regs;
    const auto at = [](void (*code)()) { return reinterpret_cast<uint64_t>(code); };
    if (r.rip >= at(&kvm_flush_resume) && r.rip < at(&kvm_flush_resume_end)) {
        if (r.rip < at(&kvm_flush_resume_done)) return;
        r.rip = r.rip == at(&kvm_flush_resume_done) ? at(&kvm_flush_resume_saved) : at(&kvm_flush_resume); // RAX saved still, or back
        run.kvm_dirty_regs |= KVM_SYNC_X86_REGS;
        return;
    }
    auto *frame = reinterpret_cast<uint64_t *>(kvm_flush_frames + 128 * vp + 64);
    frame[0] = r.rip;
    frame[1] = 0x08;
    frame[2] = r.rflags;
    frame[3] = r.rsp;
    frame[4] = 0x10;
    r.rsp = reinterpret_cast<uint64_t>(frame);
    r.rip = at(&kvm_flush_resume);
    r.rflags &= ~uint64_t{0x200};
    run.kvm_dirty_regs |= KVM_SYNC_X86_REGS;
}

// Whether an exception or an interrupt was on its way into the VP as it stopped (its delivery met a page KVM had yet to map):
// KVM delivers it at the next entry, on whatever RIP and RSP the VP has then.
bool event_under_way(const vp_slot &s) {
    kvm_vcpu_events events{};
    if (ioctl(s.fd, KVM_GET_VCPU_EVENTS, &events) < 0) return false;
    return events.exception.injected || events.exception.pending || events.interrupt.injected || events.nmi.injected;
}

// The VP's TLB flushed by KVM at its next entry, its registers as they are: a changed control register does that
// (KVM_SET_SREGS resets the VP's MMU and flushes), here CR4.PCE, which means nothing at CPL 0. Some microseconds.
void flush_from_host(const vp_slot &s) {
    kvm_sregs sregs{};
    if (ioctl(s.fd, KVM_GET_SREGS, &sregs) < 0) { fail("KVM_GET_SREGS (a flush)"); return; }
    sregs.cr4 ^= 0x100;
    if (ioctl(s.fd, KVM_SET_SREGS, &sregs) < 0) fail("KVM_SET_SREGS (a flush)");
}

// Before each entry with several VPs: marked running first, so an edit after this look waits for it (remote_invalidate);
// its TLB flushed where the tables changed since it last entered or its host side asked. One asleep at its hlt flushes
// itself as it wakes; its registers are left as they are.
void before_entry(vp_slot &s, kvm_run &run, unsigned vp, bool first) {
    s.running.store(true, std::memory_order_seq_cst);
    if (first) { // the entry reloads CR3 itself, and there are no stopped registers yet
        kvm_flush_lines[vp].seen.store(kvm_tables_generation.load(std::memory_order_seq_cst), std::memory_order_seq_cst);
        return;
    }
    if (s.sleeps_at_hlt.load(std::memory_order_seq_cst)) return;
    if (kvm_flush_lines[vp].behind() || s.flush_requested.load(std::memory_order_acquire)) {
        s.flush_requested.store(false, std::memory_order_release);
        const uint64_t generation = kvm_tables_generation.load(std::memory_order_seq_cst);
        // An event under way is the interrupted code's: delivered on the stub it would hand its handler the stub's RIP and RSP,
        // and a fault's handler goes on in C below that RSP, over the other VPs' slots. Its flush is KVM's then.
        if (switches.flush_from_host || event_under_way(s)) flush_from_host(s), ++vp_counts.host_flushes;
        else redirect_through_flush(run, vp);
        kvm_flush_lines[vp].seen.store(generation, std::memory_order_seq_cst);
        ++vp_counts.entry_flushes;
    }
    // A kick for the resident handler, sent where the target's APIC was not on yet: its interrupt now.
    if (s.kick_pending.load(std::memory_order_acquire) && !vp_kick_fn && apic.kick_handler && vp_apics[vp].configured) {
        kvm_msi msi{};
        msi.address_lo = 0xFEE00000u | (vp << 12);
        msi.data = apic_wake_vector;
        ioctl(state.vm, KVM_SIGNAL_MSI, &msi);
    }
}

// KVM_VP_WATCH=ms (a test switch; 0: at SIGUSR2 only): every VP stopped that often and where it stands said. The VP may be stopped
// anywhere, inside a lock of C's too: no lock is taken here (write, no stdio, no dladdr), and frames are the image's offsets.
uint64_t vp_watch_image{};
std::atomic<bool> vp_watch_asked{};
void report_vp(unsigned vp, vp_slot &s, kvm_run &run) {
    const kvm_regs &r = run.s.regs.regs;
    kvm_mp_state mp{};
    ioctl(s.fd, KVM_GET_MP_STATE, &mp);
    // Its timer as noted and as the APIC has it, and the APIC's interrupts of the runtime's class (0xE0-0xFF: F0 the timer,
    // F1 the wake): asked for and in service (one left in service keeps every other out).
    struct { kvm_msrs header; kvm_msr_entry entry; } deadline{};
    deadline.header.nmsrs = 1;
    deadline.entry.index = msr_tsc_deadline;
    ioctl(s.fd, KVM_GET_MSRS, &deadline);
    kvm_lapic_state lapic{};
    ioctl(s.fd, KVM_GET_LAPIC, &lapic);
    uint32_t irr = 0, isr = 0;
    std::memcpy(&irr, lapic.regs + 0x270, 4);
    std::memcpy(&isr, lapic.regs + 0x170, 4);
    const uint64_t now = __rdtsc();
    const auto away = [&](uint64_t at) { return at ? static_cast<long long>(static_cast<double>(static_cast<int64_t>(at - now)) * 1e6 / static_cast<double>(state.tsc_hz)) : 0ll; };
    struct line { char text[1200]; int used; } l;
    l.used = std::snprintf(l.text, sizeof l.text, "[kvm-vp] VP %u rip %llx rsp %llx rflags %llx mp %u; hlt %d woken %d halted %d kick %d deferred %d; seen %llu of %llu; "
                           "tables held %d; timer noted %d (%lld us) in the APIC %d (%lld us); asked %08x in service %08x EOI flag %u; frames",
                           vp, (unsigned long long)(r.rip - vp_watch_image), (unsigned long long)r.rsp, (unsigned long long)r.rflags, mp.mp_state,
                           s.sleeps_at_hlt.load(), vp_apics[vp].woken.load(), vp_apics[vp].halted.load(), s.kick_pending.load(), s.kick_deferred.load(),
                           (unsigned long long)kvm_flush_lines[vp].seen.load(), (unsigned long long)kvm_tables_generation.load(), tables_owner.load() != 0,
                           vp_apics[vp].armed != 0, away(vp_apics[vp].armed), deadline.entry.data != 0, away(deadline.entry.data), irr, isr, kvm_flush_lines[vp].eoi_flag);
    // One at a time: the walk keeps its modules in one place. (A lock of the host sides' alone: its holder is never stopped.)
    static std::atomic_flag walking = ATOMIC_FLAG_INIT;
    while (walking.test_and_set(std::memory_order_acquire)) sched_yield();
    struct done { ~done() { walking.clear(std::memory_order_release); } } leaving;
    const uint64_t g[16] = {r.rax, r.rcx, r.rdx, r.rbx, r.rsp, r.rbp, r.rsi, r.rdi, r.r8, r.r9, r.r10, r.r11, r.r12, r.r13, r.r14, r.r15};
    // In a system call's stub the caller is in RCX (SYSCALL's), RSP as it was.
    const auto stub = reinterpret_cast<uint64_t>(&kvm_syscall);
    const bool in_call = r.rip >= stub && r.rip < stub + 32;
    if (!code_memory::contains(r.rip, 1))
        sysv_unwind::walk(in_call ? r.rcx : r.rip, g, in_call, [](uint64_t pc, void *opaque) noexcept {
            auto &l = *static_cast<line *>(opaque);
            if (l.used < 1100) l.used += std::snprintf(l.text + l.used, sizeof l.text - static_cast<size_t>(l.used), " %llx", (unsigned long long)(pc - vp_watch_image));
            // (The entry is the last: above it is the end of the stack.)
            return l.used >= 1100 || code_memory::contains(pc, 1) || pc == reinterpret_cast<uint64_t>(&kvm_payload_return);
        }, &l);
    l.text[l.used++] = '\n';
    [[maybe_unused]] const ssize_t written = write(2, l.text, static_cast<size_t>(l.used));
}
// KVM_VP_PROFILE=path (a test switch): every VP sampled KVM_VP_PROFILE_HZ (250) times a second from KVM_VP_PROFILE_DELAY_S on: where it
// is and its frames, or on its host side the call it is in, by the same frames. Kept in memory, written as the VM closes: lines of
// unix ns, VP, v (in the VM), h (its host side) or z (asleep at a hlt), and the image's offsets innermost first (j: the JIT's code).
struct vp_sample { uint64_t ns; uint8_t vp, where, count; uint64_t pc[14]; };
vp_sample *vp_samples{};
constexpr size_t vp_sample_most = 1u << 20;
std::atomic<size_t> vp_sampled{};
std::atomic<bool> vp_profile_stop{};
std::thread vp_profile_thread;
void sample_vp(unsigned vp, vp_slot &s, bool host) {
    const size_t at = vp_sampled.fetch_add(1, std::memory_order_relaxed);
    if (at >= vp_sample_most) return;
    vp_sample &m = vp_samples[at];
    timespec now{};
    clock_gettime(CLOCK_REALTIME, &now);
    m.ns = static_cast<uint64_t>(now.tv_sec) * 1000000000ull + static_cast<uint64_t>(now.tv_nsec);
    m.vp = static_cast<uint8_t>(vp);
    m.where = host ? 'h' : s.sleeps_at_hlt.load(std::memory_order_relaxed) ? 'z' : 'v';
    const kvm_regs &r = s.run->s.regs.regs;
    m.pc[0] = r.rip, m.count = 1;
    if (m.where == 'z' || code_memory::contains(r.rip, 1)) return;
    const uint64_t g[16] = {r.rax, r.rcx, r.rdx, r.rbx, r.rsp, r.rbp, r.rsi, r.rdi, r.r8, r.r9, r.r10, r.r11, r.r12, r.r13, r.r14, r.r15};
    const auto stub = reinterpret_cast<uint64_t>(&kvm_syscall);
    const bool in_call = r.rip >= stub && r.rip < stub + 32;
    static std::atomic_flag walking = ATOMIC_FLAG_INIT; // (constant: no guard; the walk keeps its modules in one place)
    while (walking.test_and_set(std::memory_order_acquire)) sched_yield();
    sysv_unwind::walk(in_call ? r.rcx : r.rip, g, in_call, [](uint64_t pc, void *opaque) noexcept {
        auto &m = *static_cast<vp_sample *>(opaque);
        if (m.count < 14) m.pc[m.count++] = pc;
        return m.count == 14 || code_memory::contains(pc, 1) || pc == reinterpret_cast<uint64_t>(&kvm_payload_return);
    }, &m);
    walking.clear(std::memory_order_release);
}
void start_vp_profile() {
    static std::once_flag once;
    std::call_once(once, [] {
        if (!test_env("KVM_VP_PROFILE")) return;
        const char *hz = test_env("KVM_VP_PROFILE_HZ"), *delay = test_env("KVM_VP_PROFILE_DELAY_S");
        const auto period = std::chrono::nanoseconds(1000000000ull / std::max(1ull, hz ? std::strtoull(hz, nullptr, 10) : 250));
        const auto wait = std::chrono::seconds(delay ? std::strtoull(delay, nullptr, 10) : 0);
        vp_samples = static_cast<vp_sample *>(mmap(nullptr, vp_sample_most * sizeof(vp_sample), PROT_READ | PROT_WRITE,
                                                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
        if (vp_samples == MAP_FAILED) { vp_samples = nullptr; return; }
        sysv_unwind::walk_from_here([](uint64_t, void *) noexcept { return false; }, nullptr);
        vp_profile_thread = std::thread([period, wait] {
            for (const auto until = std::chrono::steady_clock::now() + wait; std::chrono::steady_clock::now() < until && !vp_profile_stop;)
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            for (auto next = std::chrono::steady_clock::now(); !vp_profile_stop; std::this_thread::sleep_until(next)) {
                next += period;
                for (unsigned v = 0; v < max_vps; ++v) {
                    vp_slot &s = vp_slots[v];
                    if (!s.created || !s.entered) continue;
                    // Asleep, or on its host side since: from here, its registers as it left the VM. Else at its stop.
                    if (s.sleeps_at_hlt.load() || !s.running.load()) sample_vp(v, s, !s.sleeps_at_hlt.load());
                    else s.sample.store(true), stop_vp(v);
                }
            }
        });
    });
}
void write_vp_profile() {
    if (!vp_samples || !vp_profile_thread.joinable()) return;
    vp_profile_stop = true;
    vp_profile_thread.join();
    Dl_info image{};
    dladdr(reinterpret_cast<void *>(&kvm_guest_entry), &image);
    const auto base = reinterpret_cast<uint64_t>(image.dli_fbase);
    if (FILE *f = std::fopen(test_env("KVM_VP_PROFILE"), "w")) {
        const size_t n = std::min(vp_sampled.load(), vp_sample_most);
        for (size_t i = 0; i < n; ++i) {
            const vp_sample &m = vp_samples[i];
            std::fprintf(f, "%llu %u %c", (unsigned long long)m.ns, m.vp, m.where ? m.where : '?');
            for (unsigned k = 0; k < m.count; ++k)
                if (code_memory::contains(m.pc[k], 1)) std::fprintf(f, " j%llx", (unsigned long long)m.pc[k]);
                else {
                    Dl_info in{};
                    if (m.pc[k] - base < 0x10000000) std::fprintf(f, " %llx", (unsigned long long)(m.pc[k] - base));
                    else if (dladdr(reinterpret_cast<void *>(m.pc[k]), &in) && in.dli_fname)
                        std::fprintf(f, " %s!%s", std::strrchr(in.dli_fname, '/') ? std::strrchr(in.dli_fname, '/') + 1 : in.dli_fname, in.dli_sname ? in.dli_sname : "?");
                    else std::fprintf(f, " ?");
                }
            std::fputc('\n', f);
        }
        std::fclose(f);
        std::fprintf(stderr, "[kvm-vp] %zu samples written\n", n);
    }
    munmap(vp_samples, vp_sample_most * sizeof(vp_sample));
    vp_samples = nullptr;
}
void start_vp_watch() {
    static std::once_flag once;
    std::call_once(once, [] {
        const char *e = test_env("KVM_VP_WATCH");
        if (!e) return;
        const unsigned ms = static_cast<unsigned>(std::strtoul(e, nullptr, 10));
        Dl_info image{};
        dladdr(reinterpret_cast<void *>(&kvm_guest_entry), &image);
        vp_watch_image = reinterpret_cast<uint64_t>(image.dli_fbase);
        sysv_unwind::walk_from_here([](uint64_t, void *) noexcept { return false; }, nullptr); // (its list of modules, made now)
        struct sigaction asked{};
        asked.sa_handler = [](int) { vp_watch_asked.store(true); };
        asked.sa_flags = SA_RESTART;
        sigaction(SIGUSR2, &asked, nullptr);
        std::thread([ms] {
            for (unsigned waited = 0;; waited += 100) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                if (!vp_watch_asked.exchange(false) && (!ms || waited < ms)) continue;
                waited = 0;
                if (!state.initialized) continue;
                for (unsigned v = 0; v < max_vps; ++v)
                    if (vp_slots[v].created && vp_slots[v].tid) vp_slots[v].report.store(true), stop_vp(v);
                // One that has not said it is on its host side, in a system call or a service: its registers as it left the VM.
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                for (unsigned v = 0; v < max_vps; ++v)
                    if (vp_slots[v].created && vp_slots[v].entered && vp_slots[v].report.exchange(false)) {
                        const kvm_regs &r = vp_slots[v].run->s.regs.regs;
                        char text[200];
                        const int n = std::snprintf(text, sizeof text, "[kvm-vp] VP %u on its host side: call %llu (%llx %llx %llx %llx), running %d\n", v,
                                                    (unsigned long long)r.rax, (unsigned long long)r.rdi, (unsigned long long)r.rsi, (unsigned long long)r.rdx,
                                                    (unsigned long long)r.r10, vp_slots[v].running.load());
                        [[maybe_unused]] const ssize_t written = write(2, text, static_cast<size_t>(n));
                        report_vp(v, vp_slots[v], *vp_slots[v].run);
                    }
            }
        }).detach();
    });
}

// A kick for the host side (vp_kick's where no IPI carries it), on this VP's thread with its stopped registers; put off
// while its VM side is inside an edit of the tables (after_tables_release brings it out again).
void take_host_kick(vp_slot &s, kvm_run &run) {
    if (!vp_kick_fn || !s.kick_pending.load(std::memory_order_acquire)) return;
    if (tables_owner.load(std::memory_order_relaxed) == this_thread_identity()) {
        s.kick_deferred.store(true, std::memory_order_release);
        return;
    }
    if (s.kick_pending.exchange(false, std::memory_order_acq_rel)) vp_kick_fn(vp_kick_opaque, run.s.regs.regs.rip);
}
} // namespace

unsigned abandon(const char *reason, unsigned patience_ms) {
    const unsigned inside = runs_inside.load();
    const auto began = std::chrono::steady_clock::now();
    const auto ms = [&] { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count(); };
    note_abandoned(reason);
    // (Asked again until all are out: one may have been about to enter, or to sleep, as it was asked.)
    while (runs_inside.load() && ms() < patience_ms) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ask_all_out();
    }
    const unsigned left = runs_inside.load();
    std::fprintf(stderr, "[kvm] the guest left from outside (%s): %u of %u VPs out of the VM after %lld ms\n", reason, inside - std::min(inside, left), inside,
                 static_cast<long long>(ms()));
    return left;
}

const char *abandoned_reason() {
    return guest_abandoned.load(std::memory_order_acquire) ? abandon_reason : nullptr;
}

int enter(int (*fn)(void *), void *arg) {
    mark_all_written();
    if (!state.initialized || !fn) return -1;
    // The thread's VP: the one it was prepared for, VP 0 for the first to enter unprepared, else one made now.
    if (tl_vp == ~0u && vp0_taken.exchange(true) && !prepare_vcpu_thread()) return -1;
    const unsigned vp = tl_vp == ~0u ? 0 : tl_vp;
    vp_slot &slot = vp_slots[vp];
    if (vp == 0) {
        if (state.running) return -1;
        if (!attach_current_thread()) return -1;
        tl_vp = 0;
        dynamic.vcpu_thread = pthread_self();
    }
    if (!slot.entered) {
        slot.tid = static_cast<pid_t>(syscall(SYS_gettid));
        slot.created = true;
    }
    static const char *const profile_path = std::getenv("KVM_PROFILE"); // read once: enter runs every frame
    if (vp == 0 && !profiler.running && !profiler.tried && profile_path) {
        profiler.tried = true;
        const char *path = profile_path;
        profiler.file = std::fopen(path, "w");
        static char sample_buffer[1 << 16];
        if (profiler.file) std::setvbuf(profiler.file, sample_buffer, _IOFBF, sizeof sample_buffer);
        const char *hz = std::getenv("KVM_PROFILE_HZ");
        const uint64_t rate = hz ? std::max(10ull, std::strtoull(hz, nullptr, 10)) : 1000;
        profiler.period_ns = 1000000000ull / rate;
        if (profiler.file && install_kick() && pthread_create(&profiler.thread, nullptr, &profiler_thread, nullptr) == 0) {
            profiler.running = true;
            Dl_info image{};
            dladdr(reinterpret_cast<void *>(&kvm_guest_entry), &image);
            timespec anchor{};
            clock_gettime(CLOCK_REALTIME, &anchor);
            std::fprintf(profiler.file, "# image_base=%llx image=%s code_pool_samples_resolve_through=XBOX_NATIVE_MAP tsc=%llu tsc_hz=%llu unix_ns=%llu\n",
                         (unsigned long long)reinterpret_cast<uintptr_t>(image.dli_fbase), image.dli_fname ? image.dli_fname : "?",
                         (unsigned long long)__rdtsc(), (unsigned long long)state.tsc_hz,
                         (unsigned long long)anchor.tv_sec * 1000000000ull + anchor.tv_nsec);
            std::fprintf(profiler.file, "unix_ns,rip,frames...\n");
            char maps_path[4096];
            std::snprintf(maps_path, sizeof maps_path, "%s.maps", path);
            FILE *in = std::fopen("/proc/self/maps", "r"), *out = std::fopen(maps_path, "w");
            if (in && out) {
                char line[1024];
                while (std::fgets(line, sizeof line, in)) std::fputs(line, out);
            } else std::fprintf(stderr, "[kvm-profile] could not save %s\n", maps_path);
            if (in) std::fclose(in);
            if (out) std::fclose(out);
            std::fprintf(stderr, "[kvm-profile] sampling the vCPU at %llu Hz into %s\n", (unsigned long long)rate, path);
        } else {
            std::fprintf(stderr, "[kvm-profile] could not start the profiler into %s\n", path);
            if (profiler.file) std::fclose(profiler.file);
            profiler.file = nullptr;
        }
    }
    if (tables_guard busy; !state.scanned) { // (with several VPs, one thread's work: the others wait for it)
        bool ignored{};
        if (!scan_maps(0, ignored)) return -1;
        state.scanned = true;
        std::fprintf(stderr, "[kvm] gave the VM %zu host regions; page tables %zu KiB\n",
                     state.region_count, state.pool_used >> 10);
    }
    if (!slot.entered) {
        // This thread's TLS (the runtime's per-VP state is read there, the fault path's too) and stack in the VM now: a
        // fault inside the fault path could not be filled.
        {
            tables_guard busy;
            bool found{};
            for (const uintptr_t at : {reinterpret_cast<uintptr_t>(&tl_vp), reinterpret_cast<uintptr_t>(&slot)})
                if (!region_for(at) && !scan_maps(at, found)) return -1;
        }
        // Paravirtual EOI: the flag's guest-physical address.
        if (const region *r = region_for(reinterpret_cast<uintptr_t>(&kvm_flush_lines[vp].eoi_flag))) {
            struct { kvm_msrs header; kvm_msr_entry entry; } pv{};
            pv.header.nmsrs = 1;
            pv.entry = {MSR_KVM_PV_EOI_EN, 0, (r->gpa + (reinterpret_cast<uintptr_t>(&kvm_flush_lines[vp].eoi_flag) - r->hva)) | KVM_MSR_ENABLED};
            kvm_flush_lines[vp].eoi_enabled = ioctl(slot.fd, KVM_SET_MSRS, &pv) == 1;
            if (vp == 0) std::fprintf(stderr, "[kvm-apic] paravirtual EOI %s\n", kvm_flush_lines[vp].eoi_enabled ? "on" : "refused");
        }
        slot.entered = true;
    }
    payload p{fn, arg};
    kvm_regs regs{};
    regs.rip = reinterpret_cast<uintptr_t>(&kvm_guest_entry);
    regs.rdi = reinterpret_cast<uintptr_t>(&resident_payload);
    regs.rsi = reinterpret_cast<uintptr_t>(&p);
    regs.rsp = vp ? reinterpret_cast<uintptr_t>(slot.block + vp_block_bytes) : reinterpret_cast<uintptr_t>(state.stack + stack_bytes);
    regs.rflags = (apic.handler || apic.wake_handler || apic.kick_handler) ? 0x202 : 0x2;
    if (ioctl(slot.fd, KVM_SET_REGS, &regs) < 0) return fail("KVM_SET_REGS"), -1;
    kvm_sregs sregs{};
    if (ioctl(slot.fd, KVM_GET_SREGS, &sregs) < 0) return fail("KVM_GET_SREGS"), -1;
    uint64_t fs_base;
    asm volatile("rdfsbase %0" : "=r"(fs_base));
    sregs.fs.base = fs_base;
    if (ioctl(slot.fd, KVM_SET_SREGS, &sregs) < 0) return fail("KVM_SET_SREGS"), -1;
    if (vp == 0) state.tables_dirty = false;
    // The guest entry reloads CR3: the tables as they are now.
    kvm_flush_lines[vp].seen.store(kvm_tables_generation.load(std::memory_order_seq_cst), std::memory_order_seq_cst);
    sigset_t kick_set, thread_mask;
    sigemptyset(&kick_set);
    sigaddset(&kick_set, SIGRTMIN + kick_signal_offset);
    pthread_sigmask(SIG_SETMASK, nullptr, &thread_mask);
    {
        sigset_t run_mask = thread_mask;
        sigdelset(&run_mask, SIGRTMIN + kick_signal_offset);
        alignas(8) unsigned char raw[sizeof(kvm_signal_mask) + 8]{}; // the kernel's 8-byte sigset follows len
        auto *mask = reinterpret_cast<kvm_signal_mask *>(raw);
        mask->len = 8;
        std::memcpy(mask->sigset, &run_mask, 8);
        if (ioctl(slot.fd, KVM_SET_SIGNAL_MASK, mask) < 0) return fail("KVM_SET_SIGNAL_MASK"), -1;
    }
    pthread_sigmask(SIG_BLOCK, &kick_set, nullptr);
    struct restore_mask { sigset_t mask; ~restore_mask() { pthread_sigmask(SIG_SETMASK, &mask, nullptr); } } restore{thread_mask};
    kvm_run &run = *slot.run;
    run.kvm_valid_regs = KVM_SYNC_X86_REGS;
    run.kvm_dirty_regs = 0;
    // From here a failure leaves the guest mid-run, with whatever it held (el1::abandoned_reason).
    struct abandon_on_failure {
        vp_slot &slot;
        bool returned{};
        explicit abandon_on_failure(vp_slot &s) : slot(s) { runs_inside.fetch_add(1), slot.inside.store(true, std::memory_order_seq_cst); }
        ~abandon_on_failure() {
            slot.inside.store(false, std::memory_order_seq_cst);
            if (!returned) note_abandoned("its run in the VM stopped where KVM cannot follow (the [kvm] lines say where)");
            runs_inside.fetch_sub(1);
        }
    } running{slot};
    for (bool first = true;;) {
        if (guest_abandoned.load(std::memory_order_acquire)) return -1;
        const bool many = many_vps.load(std::memory_order_acquire);
        if (many) {
            if (!first) take_host_kick(slot, run);
            before_entry(slot, run, vp, first);
        }
        first = false;
        if (vp == 0) state.running = true;
        const int rc = ioctl(slot.fd, KVM_RUN, 0);
        if (vp == 0) state.running = false;
        if (many) slot.running.store(false, std::memory_order_release);
        if (rc < 0) {
            if (errno == EINTR || errno == EAGAIN) {
                run.immediate_exit = 0;
                const timespec now{0, 0};
                while (sigtimedwait(&kick_set, nullptr, &now) > 0) {}
#if EMUSYNE_TEST_ENV
                if (slot.report.exchange(false)) report_vp(vp, slot, run);
                if (slot.sample.exchange(false)) sample_vp(vp, slot, false);
#endif
                if (vp) continue; // (its kick and the tables' generation are looked at as it enters again)
                if (profiler.file && __atomic_exchange_n(&profiler.pending, 0, __ATOMIC_ACQ_REL)) record_sample();
                if (__atomic_exchange_n(&dynamic.fired, 0, __ATOMIC_ACQ_REL)) {
                    ++dynamic.handled;
                    const uint64_t next = dynamic.handler
                        ? dynamic.handler(dynamic.opaque, run.s.regs.regs.rip, __rdtsc(), timer_registers{}) : 0;
                    const uint64_t current = dynamic.target, watchdog = next > dynamic.grace ? next - dynamic.grace : 1;
                    if (next) dynamic.target = current && current < watchdog ? current : watchdog;
                } else if (dynamic.handler) ++dynamic.stale;
                continue;
            }
            fail("KVM_RUN");
            dump_vcpu("KVM_RUN error");
            return -1;
        }
        ++state.exits.exits;
        kvm_regs &r = run.s.regs.regs;
        if (run.exit_reason == KVM_EXIT_IO && run.io.direction == KVM_EXIT_IO_OUT) {
            switch (run.io.port) {
                case 0xE0:
                    forward_syscall(r);
                    // Several VPs: the OUT stepped over here, so the registers are where the VP goes on. KVM steps over it
                    // itself only where RIP is as it left it, and the entry may send the VP elsewhere first (a flush, a kick).
                    if (many) r.rip += 2;
                    run.kvm_dirty_regs = KVM_SYNC_X86_REGS;
                    continue;
                case 0xE9: {
                    const unsigned id = static_cast<unsigned>(r.rdi);
                    const auto &h = id < state.services.size() ? state.services[id] : host_service_handler{};
                    r.rax = h.invoke ? static_cast<uint64_t>(static_cast<int64_t>(h.invoke(h.opaque, reinterpret_cast<void *>(r.rsi))))
                                     : static_cast<uint64_t>(-1);
                    if (vp == 0 && !many && state.tables_dirty) {
                        r.rip = reinterpret_cast<uintptr_t>(&kvm_service_return_flush);
                        state.tables_dirty = false;
                        ++state.service_flushes;
                    }
                    if (many) r.rip += 2; // (as 0xE0's)
                    run.kvm_dirty_regs = KVM_SYNC_X86_REGS;
                    continue;
                }
                case 0xE8:
                    running.returned = true;
                    return static_cast<int>(r.rax);
                case 0xEA: {
                    const auto *frame = reinterpret_cast<const uint64_t *>(r.rsp);
                    std::fprintf(stderr, "[kvm] unhandled resident vector: frame %llx %llx %llx %llx %llx %llx\n",
                                 (unsigned long long)frame[0], (unsigned long long)frame[1], (unsigned long long)frame[2],
                                 (unsigned long long)frame[3], (unsigned long long)frame[4], (unsigned long long)frame[5]);
                    dump_vcpu("unhandled resident vector");
                    return -1;
                }
                case 0xEB: {
                    // RSP: the context part (kvm_entry.S, pc_kvm.cpp's fault_fatal).
                    const auto &unclaimed = *reinterpret_cast<const host_memory::x86_64_fault_context *>(r.rsp);
                    report_context(unclaimed);
                    char reason[160];
                    std::snprintf(reason, sizeof reason, "a fault nothing claimed, error %#llx at %#llx, pc %#llx",
                                  static_cast<unsigned long long>(unclaimed.error),
                                  static_cast<unsigned long long>(unclaimed.address),
                                  static_cast<unsigned long long>(unclaimed.pc));
                    note_abandoned(reason);
                    return -1;
                }
                default: break;
            }
        }
        char why[64];
        std::snprintf(why, sizeof why, "unexpected exit %u", run.exit_reason);
        dump_vcpu(why);
        if (run.exit_reason == KVM_EXIT_FAIL_ENTRY)
            std::fprintf(stderr, "[kvm]   entry failure reason %llx\n", run.fail_entry.hardware_entry_failure_reason);
        if (run.exit_reason == KVM_EXIT_INTERNAL_ERROR) std::fprintf(stderr, "[kvm]   internal suberror %u\n", run.internal.suberror);
        if (run.exit_reason == KVM_EXIT_MMIO)
            std::fprintf(stderr, "[kvm]   MMIO at guest-physical %llx (no memslot)\n", run.mmio.phys_addr);
        return -1;
    }
}

bool shutdown() {
    // (A guest left mid-run: the other VPs' threads are on their way out. One that does not come keeps the VM.)
    for (unsigned waited = 0; guest_abandoned.load() && runs_inside.load() && waited < 1000; ++waited) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (guest_abandoned.load() && runs_inside.load()) return false;
    const std::lock_guard alone(asking);
    write_vp_profile();
    if (state.initialized && test_env("KVM_VP_STATS")) {
        const auto n = [](const std::atomic<uint64_t> &c) { return static_cast<unsigned long long>(c.load()); };
        const auto &t = apic.stats;
        std::fprintf(stderr, "[kvm-vp] exits: %llu calls, %llu services, %llu fills; edits seen by others: %llu waited for, %llu with none to wait for; %llu flush "
                             "IPIs, %llu stops, %llu flushes at an entry (%llu KVM's)\n",
                     (unsigned long long)state.exits.forwarded_syscalls, (unsigned long long)state.exits.host_services, (unsigned long long)state.exits.fills,
                     n(vp_counts.remote_invalidations), n(vp_counts.remote_alone), n(vp_counts.flush_ipis), n(vp_counts.remote_kicks), n(vp_counts.entry_flushes),
                     n(vp_counts.host_flushes));
        std::fprintf(stderr, "[kvm-vp] edits flushed for: %llu of one window's users, %llu of every VP; the windows' users:", n(vp_counts.window_edits), n(vp_counts.other_edits));
        for (unsigned i = 0; i < windows_known; ++i) std::fprintf(stderr, " %x", windows[i].vps);
        std::fprintf(stderr, "\n");
        std::fprintf(stderr, "[kvm-vp] timers: %llu written, %llu left as armed, %llu the same; %llu interrupts (%llu early, %llu unwanted); %llu halts, %llu wakes "
                             "(%llu sent), kicks %llu in the VM, %llu by a stop, %llu joined\n",
                     (unsigned long long)t.arms, (unsigned long long)t.lazy_arms, (unsigned long long)t.same_arms, (unsigned long long)t.interrupts,
                     (unsigned long long)t.early_fires, (unsigned long long)t.unwanted_fires, (unsigned long long)t.halts, (unsigned long long)t.wakes,
                     (unsigned long long)t.wakes_requested, (unsigned long long)t.kicks_in_vm, (unsigned long long)t.kicks_by_host, (unsigned long long)t.kicks_joined);
        for (size_t i = 0; i < state.syscalls.size(); ++i)
            if (state.syscalls[i] > 5000) std::fprintf(stderr, "[kvm-vp]   call %zu: %llu\n", i, (unsigned long long)state.syscalls[i]);
    }
    if (dynamic.thread_running) {
        dynamic.stop = 1;
        pthread_join(dynamic.thread, nullptr);
        dynamic.thread_running = false;
    }
    dynamic.handler = nullptr;
    dynamic.target = 0;
    if (profiler.running) {
        profiler.stop = 1;
        pthread_join(profiler.thread, nullptr);
        std::fprintf(stderr, "[kvm-profile] %llu samples\n", (unsigned long long)profiler.samples);
        std::fclose(profiler.file);
        profiler = {};
    }
    wakes_open = false;
    while (wakes_under_way.load()) sched_yield();
    // The VPs after the first: their vCPUs and stacks (the VM's memory ends with it).
    for (unsigned vp = 1; vp < max_vps; ++vp) {
        vp_slot &s = vp_slots[vp];
        if (s.run) munmap(s.run, state.run_bytes);
        if (s.fd >= 0) close(s.fd);
        if (s.block) munmap(s.block, vp_block_bytes);
    }
    for (vp_slot &s : vp_slots) s.~vp_slot(), new (&s) vp_slot{};
    for (vp_apic_state &a : vp_apics) a.~vp_apic_state(), new (&a) vp_apic_state{};
    for (auto &each : vp_guards) each = {};
    for (flush_line &line : kvm_flush_lines) {
        line.seen.store(0);
        line.eoi_flag = 0;
        line.eoi_enabled = false;
    }
    for (bool &f : vp_in_fault) f = false;
    many_vps.store(false);
    vps_bound.store(1);
    vp0_taken.store(false);
    vp_guards_used.store(false);
    vp_kick_fn = nullptr;
    vp_kick_opaque = nullptr;
    tables_owner.store(0);
    tables_depth = 0;
    pending_generation = 0;
    pending_vps = 0;
    windows_known = windows_last = 0;
    if (state.run && state.run != MAP_FAILED) munmap(state.run, state.run_bytes);
    if (state.vcpu >= 0) close(state.vcpu);
    if (state.vm >= 0) close(state.vm);
    if (state.kvm >= 0) close(state.kvm);
    // The next VM reuses the mappings. A second shutdown (the GUI's, after the emulation thread's own) finds none and
    // leaves the kept ones as they are: forgetting them would leave them mapped and make the next VM map its own.
    auto keep = [](uint8_t *&kept, uint8_t *mapping) {
        if (mapping && mapping != MAP_FAILED) kept = mapping;
    };
    keep(kept_pool, state.pool);
    keep(kept_arena, state.arena);
    keep(kept_stack, state.stack);
    dynamic.fired = 0;
    const uint64_t host_marks = wlog.host_marks, host_all_marks = wlog.host_all_marks;
    wlog = {};
    wlog.host_marks = host_marks;
    wlog.host_all_marks = host_all_marks;
    const exit_stats exits = state.exits;
    const auto syscalls = state.syscalls;
    const uint64_t faults = state.faults, mappings = state.mappings, flushes = state.service_flushes;
    const resident_timer_stats timer = apic.stats;
    uint64_t arms[guard_pages], hits[guard_pages], late_opens[guard_pages];
    for (unsigned i = 0; i != guard_pages; ++i) {
        arms[i] = guards[i].arms; hits[i] = guards[i].hits; late_opens[i] = guards[i].late_opens;
    }
    state.~runtime();
    new (&state) runtime{};
    state.exits = exits;
    state.syscalls = syscalls;
    state.faults = faults; state.mappings = mappings; state.service_flushes = flushes;
    apic = {};
    apic.stats = timer;
    for (unsigned i = 0; i != guard_pages; ++i) {
        guards[i] = {};
        guards[i].arms = arms[i]; guards[i].hits = hits[i]; guards[i].late_opens = late_opens[i];
    }
    return true;
}

uint64_t generation() { return vm_generation; }
bool initialized() { return state.initialized; }
memory_stats get_memory_stats() { return {state.faults, state.mappings, state.pool_used, state.service_flushes}; }
bool add_runtime_modules() { return true; }
exit_stats get_exit_stats() { return state.exits; }

void count_syscalls_by_number(uint64_t *counts, size_t n) {
    for (size_t i = 0; i < n && i < state.syscalls.size(); ++i) counts[i] = state.syscalls[i];
}

bool log_writes(const void *pointer, size_t bytes) {
    const auto base = reinterpret_cast<uintptr_t>(pointer);
    if (!state.initialized || wlog.on || !bytes || (base & (page - 1)) || (bytes & (page - 1))) return false;
    const region *r = region_for(base);
    if (!r || base + bytes > r->hva + r->bytes) {
        std::fprintf(stderr, "[kvm] write log: %p + %zu is not inside one slot\n", pointer, bytes);
        return false;
    }
    const int flags = ioctl(state.kvm, KVM_CHECK_EXTENSION, KVM_CAP_MANUAL_DIRTY_LOG_PROTECT2);
    const uint64_t wanted = KVM_DIRTY_LOG_MANUAL_PROTECT_ENABLE | KVM_DIRTY_LOG_INITIALLY_SET;
    if (flags < 0 || (static_cast<uint64_t>(flags) & wanted) != wanted) {
        std::fprintf(stderr, "[kvm] write log: no manual-protect dirty logging (initially set)\n");
        return false;
    }
    kvm_enable_cap cap{};
    cap.cap = KVM_CAP_MANUAL_DIRTY_LOG_PROTECT2;
    cap.args[0] = wanted;
    if (ioctl(state.vm, KVM_ENABLE_CAP, &cap) < 0) return fail("KVM_ENABLE_CAP(MANUAL_DIRTY_LOG_PROTECT2)");
    kvm_userspace_memory_region slot{r->slot, KVM_MEM_LOG_DIRTY_PAGES, r->gpa, r->bytes, r->hva};
    if (ioctl(state.vm, KVM_SET_USER_MEMORY_REGION, &slot) < 0) return fail("KVM_SET_USER_MEMORY_REGION(log)");
    wlog.slot = r->slot;
    wlog.slot_pages = r->bytes / page;
    wlog.base = base;
    wlog.pages = bytes / page;
    wlog.first = (base - r->hva) / page;
    const size_t slot_words = (wlog.slot_pages + 63) / 64, words = (wlog.pages + 63) / 64;
    wlog.slot_bits.assign(slot_words, 0);
    wlog.clear_bits.assign(slot_words, 0);
    wlog.host_written.assign(words, 0);
    wlog.on = true;
    return true;
}

bool fetch_writes(uint64_t *bits, size_t pages, bool *all) {
    if (!wlog.on || pages != wlog.pages) return false;
    kvm_dirty_log log{};
    log.slot = wlog.slot;
    log.dirty_bitmap = wlog.slot_bits.data();
    if (ioctl(state.vm, KVM_GET_DIRTY_LOG, &log) < 0) return fail("KVM_GET_DIRTY_LOG");
    const size_t words = (pages + 63) / 64;
    const uint64_t shift = wlog.first & 63, word0 = wlog.first >> 6;
    for (size_t w = 0; w < words; ++w) {
        uint64_t v = wlog.slot_bits[word0 + w] >> shift;
        if (shift && word0 + w + 1 < wlog.slot_bits.size()) v |= wlog.slot_bits[word0 + w + 1] << (64 - shift);
        bits[w] = v | wlog.host_written[w];
        wlog.host_written[w] = 0;
    }
    if (pages & 63) bits[words - 1] &= (uint64_t{1} << (pages & 63)) - 1;
    *all = wlog.host_all;
    wlog.host_all = false;
    return true;
}

bool rearm_writes(const uint64_t *bits, size_t pages) {
    if (!wlog.on || pages != wlog.pages) return false;
    const size_t words = (pages + 63) / 64;
    const uint64_t shift = wlog.first & 63, word0 = wlog.first >> 6;
    bool any = false;
    std::fill(wlog.clear_bits.begin(), wlog.clear_bits.end(), 0);
    for (size_t w = 0; w < words; ++w) {
        if (!bits[w]) continue;
        any = true;
        wlog.clear_bits[word0 + w] |= bits[w] << shift;
        if (shift && word0 + w + 1 < wlog.clear_bits.size()) wlog.clear_bits[word0 + w + 1] |= bits[w] >> (64 - shift);
    }
    if (!any) return true;
    kvm_clear_dirty_log clear{};
    clear.slot = wlog.slot;
    clear.first_page = 0;
    clear.num_pages = static_cast<uint32_t>(wlog.slot_pages);
    clear.dirty_bitmap = wlog.clear_bits.data();
    if (ioctl(state.vm, KVM_CLEAR_DIRTY_LOG, &clear) < 0) return fail("KVM_CLEAR_DIRTY_LOG");
    return true;
}

void mark_all_written() { if (wlog.on) { wlog.host_all = true; ++wlog.host_all_marks; } }
write_log_stats get_write_log_stats() { return {wlog.on, wlog.host_marks, wlog.host_all_marks}; }

// The stopped vCPU's registers: KVM_CAP_SYNC_REGS, x86 encoding order.
static __u64 *stopped_register(unsigned n) {
    auto &r = vp_slots[vp_index()].run->s.regs.regs;
    __u64 *slots[16] = {&r.rax, &r.rcx, &r.rdx, &r.rbx, &r.rsp, &r.rbp, &r.rsi, &r.rdi,
                           &r.r8, &r.r9, &r.r10, &r.r11, &r.r12, &r.r13, &r.r14, &r.r15};
    return n < 16 ? slots[n] : nullptr;
}

uint64_t timer_registers::get(unsigned n) const {
    if (context) return n < 16 ? context->gpr[n] : 0;
    const __u64 *slot = stopped_register(n);
    return slot ? *slot : 0;
}

void timer_registers::set(unsigned n, uint64_t value) const {
    if (context) { if (n < 16) context->gpr[n] = value; return; }
    if (__u64 *slot = stopped_register(n)) { *slot = value; vp_slots[vp_index()].run->kvm_dirty_regs |= KVM_SYNC_X86_REGS; }
}

bool timer_registers::protect_guard(unsigned index) const {
    if (index >= guard_pages || !guards[index].page || !guards[index].handler) return false;
    guard_state &g = guards[index];
    if (g.armed) { g.wanted = true; return true; }
    if (!context) {
        // The vCPU stopped: it goes on through the flush stub, which invalidates the list's pages.
        auto &r = state.run->s.regs.regs;
        const uint64_t stub = reinterpret_cast<uintptr_t>(&kvm_checkpoint_flush);
        const uint64_t stub_end = reinterpret_cast<uintptr_t>(&kvm_checkpoint_flush_end);
        // At the stub's entry: sent there at an earlier arm, not yet begun; its list takes this page.
        const bool queued = r.rip == stub;
        // Inside it: it may have read the list already. The next stop arms this page.
        if (!queued && r.rip - stub < stub_end - stub) { ++apic.stats.refused_checkpoints; return false; }
        uint64_t *leaf = leaf_for(g.page, false);
        if (!leaf) return false;
        *leaf &= ~pte_writable;
        g.armed = g.wanted = true;
        if (queued) {
            for (uint64_t &slot : kvm_guard_flush)
                if (!slot) { slot = g.page; break; }
        } else {
            for (uint64_t &slot : kvm_guard_flush) slot = 0;
            kvm_guard_flush[0] = g.page;
            kvm_checkpoint_return = r.rip;
            r.rip = stub;
            state.run->kvm_dirty_regs |= KVM_SYNC_X86_REGS;
        }
        ++g.arms;
        return true;
    }
    if (!resident() || tables_busy) { ++apic.stats.refused_checkpoints; return false; }
    uint64_t *leaf = leaf_for(g.page, false);
    if (!leaf) { ++apic.stats.refused_checkpoints; return false; }
    *leaf &= ~pte_writable;
    invlpg(g.page);
    g.armed = g.wanted = true;
    ++g.arms;
    return true;
}

bool timer_registers::protect_checkpoint() const { return protect_guard(0); }

static void kick_handler(int) {}

static bool install_kick() {
    static bool installed = false;
    if (installed) return true;
    struct sigaction kick{};
    // KVM_RUN returns -EINTR whatever the flags; SA_RESTART keeps any other call on the vCPU thread
    // from seeing one.
    kick.sa_handler = &kick_handler;
    kick.sa_flags = SA_RESTART;
    sigemptyset(&kick.sa_mask);
    if (sigaction(SIGRTMIN + kick_signal_offset, &kick, nullptr) < 0) return fail("sigaction (vCPU kick)");
    installed = true;
    return true;
}

namespace { void kick_vcpu() {
    if (state.run) state.run->immediate_exit = 1;
    pthread_kill(dynamic.vcpu_thread, SIGRTMIN + kick_signal_offset);
} }
static void host_wait_until(uint64_t counter) {
    static volatile uint64_t never_written{};
    for (;;) {
        const uint64_t now = __rdtsc();
        if (now >= counter) return;
        const uint64_t remaining = counter - now, margin = state.tsc_hz / 500;
        if (remaining > margin) {
            const uint64_t ns = static_cast<uint64_t>(static_cast<unsigned __int128>(remaining - margin) * 1000000000 / state.tsc_hz);
            timespec t{static_cast<time_t>(ns / 1000000000), static_cast<long>(ns % 1000000000)};
            clock_nanosleep(CLOCK_MONOTONIC, 0, &t, nullptr);
            continue;
        }
        host_wait_for_change(&never_written, 0, static_cast<uint32_t>(std::max<uint64_t>(1, remaining * 1000000 / state.tsc_hz)));
    }
}

static void *dynamic_timer_thread(void *) {
    const uint64_t idle_us = 1000;
    while (!dynamic.stop) {
        const uint64_t target = dynamic.target;
        if (!target || dynamic.fired) { host_wait_for_change(&dynamic.target, target, idle_us); continue; }
        const uint64_t now = __rdtsc(), due = target + dynamic.grace;
        if (now < due) {
            host_wait_for_change(&dynamic.target, target, static_cast<uint32_t>(std::max<uint64_t>(1, (due - now) * 1000000 / state.tsc_hz)));
            continue;
        }
        uint64_t expected = target;
        if (!__atomic_compare_exchange_n(&dynamic.target, &expected, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;
        __atomic_store_n(&dynamic.fired, 1, __ATOMIC_RELEASE);
        ++dynamic.stops;
        if (state.run) state.run->immediate_exit = 1;
        pthread_kill(dynamic.vcpu_thread, SIGRTMIN + kick_signal_offset);
    }
    return nullptr;
}

struct wait_request { uint64_t counter; };
static int dynamic_wait_invoke(void *, void *request) noexcept {
    ++dynamic.waits;
    dynamic.target = 0;
    host_wait_until(static_cast<wait_request *>(request)->counter);
    return 0;
}

bool set_timer_handler(timer_handler handler, void *opaque) {
    if (state.running || !state.initialized) return false;
    dynamic.handler = handler;
    dynamic.opaque = opaque;
    if (!handler) return true;
    if (!state.services[dynamic_service].invoke &&
        !set_host_service(dynamic_service, {nullptr, sizeof(wait_request), &dynamic_wait_invoke})) return false;
    if (!install_kick()) return false;
    dynamic.grace = state.tsc_hz / 100000;
    if (!dynamic.thread_running) {
        dynamic.stop = 0;
        if (pthread_create(&dynamic.thread, nullptr, &dynamic_timer_thread, nullptr) != 0) return fail("pthread_create (dynamic timer)");
        dynamic.thread_running = true;
    }
    return true;
}

bool set_guard_page(unsigned vcpu, unsigned index, void *pointer, checkpoint_handler handler, void *opaque) {
    const auto address = reinterpret_cast<uint64_t>(pointer);
    if (vcpu != 0 || index >= guard_pages || (address & (page - 1))) return false;
    for (unsigned i = 0; i != guard_pages; ++i)
        if (address && i != index && guards[i].page == address) return false;
    unprotect_guard(index);
    guard_state &g = guards[index];
    g = {};
    g.page = address;
    g.handler = handler;
    g.opaque = opaque;
    return true;
}

bool set_checkpoint_page(unsigned vcpu, void *page, checkpoint_handler handler, void *opaque) {
    return set_guard_page(vcpu, 0, page, handler, opaque);
}

bool set_checkpoint_page(void *page, checkpoint_handler handler, void *opaque) {
    return set_guard_page(0, 0, page, handler, opaque);
}

bool protect_guard(unsigned index) {
    if (index >= guard_pages || !guards[index].page || !guards[index].handler) return false;
    guard_state &g = guards[index];
    g.wanted = true;
    if (g.armed) return true;
    tables_guard busy;
    uint64_t *leaf = leaf_for(g.page, false);
    // Not mapped yet: armed at its fill.
    if (!leaf || !(*leaf & pte_present)) return true;
    *leaf &= ~pte_writable;
    g.armed = true;
    ++g.arms;
    if (resident()) invlpg(g.page); else state.tables_dirty = true;
    return true;
}

bool protect_checkpoint() { return protect_guard(0); }

void unprotect_guard(unsigned index) {
    if (index >= guard_pages) return;
    guard_state &g = guards[index];
    g.wanted = false;
    if (!g.armed) return;
    tables_guard busy;
    if (uint64_t *leaf = leaf_for(g.page, false)) *leaf |= pte_writable;
    g.armed = false;
    if (resident()) invlpg(g.page); else state.tables_dirty = true;
}

void unprotect_checkpoint() { unprotect_guard(0); }

unsigned current_vcpu() { return 0; }

bool set_fpu_guard_page(void *page) {
    return set_guard_page(0, fpu_guard_index, page, page ? &fpu_guard_fault : nullptr, nullptr);
}

void protect_fpu_guard(bool protect) {
    if (protect) protect_guard(fpu_guard_index);
    else guards[fpu_guard_index].wanted = false;
}

fpu_guard_stats get_fpu_guard_stats() {
    const guard_state &g = guards[fpu_guard_index];
    return {g.arms, g.hits, g.late_opens};
}

uint64_t guest_counter() { return __rdtsc(); }
uint64_t guest_counter_frequency() { return state.tsc_hz; }

// MONITORX/MWAITX: user-level on AMD, with a TSC timeout.
void host_wait_for_change(const volatile uint64_t *word, uint64_t seen, uint32_t us) {
    static const bool mwaitx = [] {
        unsigned a, b, c, d;
        return __get_cpuid(0x80000001, &a, &b, &c, &d) && (c & (1u << 29));
    }();
    const uint64_t until = __rdtsc() + state.tsc_hz / 1000000 * us;
    while (*word == seen) {
        const uint64_t now = __rdtsc();
        if (now >= until) return;
        if (!mwaitx) { _mm_pause(); continue; }
        asm volatile("monitorx" ::"a"(word), "c"(0), "d"(0) : "memory");
        if (*word != seen) return;
        const uint64_t left = until - now;
        asm volatile("mwaitx" ::"a"(0), "c"(2), "b"(static_cast<uint32_t>(left > 0xffffffffu ? 0xffffffffu : left)) : "memory");
    }
}

void schedule_service_timer(uint64_t compare) { dynamic.target = compare; }
void unschedule_service_timer() { dynamic.target = 0; }

void wait_until(uint64_t counter) {
    if (!resident()) { host_wait_until(counter); return; }
    wait_request request{counter};
    call_host_service(dynamic_service, &request);
}

const volatile uint64_t *service_timer_target() { return &dynamic.target; }

bool set_resident_timer_handler(timer_handler handler, void *opaque) {
    if (state.running || !state.initialized) return false;
    apic.handler = handler;
    apic.opaque = opaque;
    for (vp_apic_state &a : vp_apics) {
        a.configured = false;
        a.armed = 0;
        a.wanted = 0;
        a.nap_until = 0;
        a.woken.store(false);
        a.halted.store(false);
    }
    if (handler) std::fprintf(stderr, "[kvm-apic] resident service timer: in-kernel x2APIC, TSC-deadline, vector %02x\n",
                              apic_timer_vector);
    return true;
}

void resident_schedule_service_timer(uint64_t compare) {
    if (!resident()) return;
    vp_apic_state &a = my_apic();
    if (!a.configured) apic_configure();
    if (many_vps.load(std::memory_order_relaxed) && !switches.exact_timers) {
        // Each write of the deadline leaves the guest (KVM, some 1.3 us), and a turn's end is put later at nearly every turn: one
        // armed for no later than this stands, and its interrupt arms what is wanted then.
        a.wanted = compare ? compare : 1;
        if (const uint64_t now = a.armed; now && now <= a.wanted) { ++apic.stats.lazy_arms; return; }
    } else if (a.wanted = compare ? compare : 1; compare == a.armed) { ++apic.stats.same_arms; return; }
    // What is noted and what the APIC has change together: the last deadline's interrupt between them (its handler arms the next)
    // would leave the note saying one and the APIC holding the other.
    uint64_t flags;
    asm volatile("pushfq; popq %0; cli" : "=r"(flags)::"memory");
    if (!a.armed) ++apic.stats.arms_from_idle;
    else if (compare > a.armed) ++apic.stats.arms_later;
    else ++apic.stats.arms_earlier;
    a.armed = compare;
    wrmsr(msr_tsc_deadline, compare ? compare : 1); // a past deadline fires at once
    ++apic.stats.arms;
    if (flags & 0x200) asm volatile("sti" ::: "memory");
}

void resident_unschedule_service_timer() {
    if (!resident()) return;
    vp_apic_state &a = my_apic();
    a.wanted = 0;
    if (!a.armed || (many_vps.load(std::memory_order_relaxed) && !switches.exact_timers)) return; // (its interrupt finds nothing wanted)
    wrmsr(msr_tsc_deadline, 0);
    a.armed = 0;
}

void resident_wait_until(uint64_t counter) {
    if (!resident()) { wait_until(counter); return; }
    ++apic.stats.waits;
    for (;;) {
        asm volatile("cli" ::: "memory");
        if (__rdtsc() >= counter) break;
        if (my_apic().wanted != counter || !my_apic().armed) resident_schedule_service_timer(counter);
        ++apic.stats.halts;
        sleep_translations();
        asm volatile("sti; hlt" ::: "memory");
        wake_translations();
    }
    asm volatile("sti" ::: "memory");
}

void resident_halt_until_event(uint64_t counter, const volatile bool *woken) {
    if (!resident()) { wait_until(counter); return; }
    ++apic.stats.waits;
    asm volatile("cli" ::: "memory");
    if (!*woken && __rdtsc() < counter) {
        if (my_apic().wanted != counter || !my_apic().armed) resident_schedule_service_timer(counter);
        ++apic.stats.halts;
        sleep_translations();
        asm volatile("sti; hlt" ::: "memory");
        wake_translations();
    }
    asm volatile("sti" ::: "memory");
}

bool resident_nap(uint64_t ticks) {
    if (!resident() || !my_apic().configured) return false;
    uint64_t flags;
    asm volatile("pushfq; popq %0" : "=r"(flags)::"memory");
    if (!(flags & 0x200)) return false;
    asm volatile("cli" ::: "memory");
    vp_apic_state &a = my_apic();
    const uint64_t prior = a.armed, until = __rdtsc() + ticks;
    if (prior && prior <= until) {
        ++apic.stats.naps;
        sleep_translations();
        asm volatile("sti; hlt" ::: "memory");
        wake_translations();
        return true;
    }
    resident_schedule_service_timer(until);
    a.nap_until = until;
    ++apic.stats.naps;
    sleep_translations();
    asm volatile("sti; hlt" ::: "memory");
    asm volatile("cli" ::: "memory");
    wake_translations();
    const bool napping = a.nap_until == until;
    a.nap_until = 0;
    if (napping) {
        if (prior) resident_schedule_service_timer(prior);
        else if (a.armed == until) resident_unschedule_service_timer();
    }
    asm volatile("sti" ::: "memory");
    return true;
}

bool set_resident_wake_handler(timer_handler handler, void *opaque) {
    if (state.running || !state.initialized) return false;
    apic.wake_handler = handler;
    apic.wake_opaque = opaque;
    return true;
}

void request_resident_wake() {
    wakes_under_way.fetch_add(1);
    struct done { ~done() { wakes_under_way.fetch_sub(1); } } leaving;
    if (!wakes_open.load() || state.vm < 0 || !vp_apics[0].configured || !apic.wake_handler) return;
    kvm_msi msi{};
    msi.address_lo = 0xFEE00000; // APIC ID 0, physical destination
    msi.data = apic_wake_vector; // fixed delivery, edge
    __atomic_add_fetch(&apic.stats.wakes_requested, 1, __ATOMIC_RELAXED);
    ioctl(state.vm, KVM_SIGNAL_MSI, &msi);
}

resident_timer_stats get_resident_timer_stats() {
    auto stats = apic.stats;
    stats.checkpoint_arms = guards[0].arms;
    stats.checkpoint_hits = guards[0].hits;
    return stats;
}

// ---- Several VPs.
namespace {
// The tables' lock (tables_guard's). Inside the VM interrupts stay off while it is held: an interrupt on the holder's VP
// cannot take it again, and a kick waits for its end.
void tables_lock() {
    const uintptr_t me = this_thread_identity();
    if (tables_owner.load(std::memory_order_relaxed) == me) { ++tables_depth; return; }
    uint64_t flags = 0;
    const bool inside = resident();
    if (inside) asm volatile("pushfq; popq %0; cli" : "=r"(flags)::"memory");
    for (uintptr_t none = 0; !tables_owner.compare_exchange_weak(none, me, std::memory_order_acquire, std::memory_order_relaxed); none = 0)
        _mm_pause();
    tables_depth = 1;
    tables_flags = inside ? flags & 0x200 : 0;
}
int host_nothing(void *) { return 0; }
// Inside the VM, after the lock is released: a kick its host side put off meanwhile goes there now (a host call exits;
// the run loop takes it before the VP enters again).
void after_tables_release() {
    if (tl_vp == ~0u || !resident() || !vp_slots[tl_vp].kick_deferred.exchange(false, std::memory_order_acq_rel)) return;
    run_on_host(&host_nothing, nullptr);
}
void tables_unlock() {
    if (--tables_depth) return;
    const uint64_t generation = std::exchange(pending_generation, 0);
    const uint32_t vps = std::exchange(pending_vps, 0);
    const uint64_t flags = tables_flags;
    tables_owner.store(0, std::memory_order_release);
    if (flags & 0x200) asm volatile("sti" ::: "memory");
    if (generation) remote_invalidate(generation, vps);
    after_tables_release();
}

// Other VPs' TLBs after an edit that took something away: each running VP flushes at the flush vector, inside the VM, and notes
// the generation. One that has its interrupts off for long, or no APIC on yet, is stopped after some 20 us (a signal: out of the VM
// whatever it runs, flushed as it enters again). An editor waiting here flushes itself for another's edit, interrupts off or not:
// two editors never wait for each other. Each VP it concerns is told first what it needs (one asleep, or outside the VM, looks at
// that as it wakes or enters), then looked at.
void send_vector(unsigned vp, unsigned vector);
void remote_invalidate(uint64_t generation, uint32_t vps) {
    const unsigned self = tl_vp;
    const bool inside = resident();
    ++(vps == every_vp ? vp_counts.other_edits : vp_counts.window_edits);
    if (switches.all_windows) vps = every_vp;
    for (unsigned v = 0; v < max_vps; ++v) {
        if (!(vps >> v & 1) || (v == self && inside)) continue; // (its own INVLPG or CR3 reload has been)
        auto &needed = kvm_flush_lines[v].needed;
        for (uint64_t was = needed.load(std::memory_order_relaxed); was < generation && !needed.compare_exchange_weak(was, generation, std::memory_order_seq_cst);) {}
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    bool waited = false;
    for (unsigned v = 0; v < max_vps; ++v) {
        if (v == self || !(vps >> v & 1) || !vp_slots[v].created || !holds_older(v, generation)) continue;
        waited = true;
        if (switches.flush_by_stop || !vp_apics[v].configured) stop_vp(v), ++vp_counts.remote_kicks;
        else send_vector(v, apic_flush_vector), ++vp_counts.flush_ipis;
    }
    if (!waited) { ++vp_counts.remote_alone; return; }
    ++vp_counts.remote_invalidations;
    const uint64_t patience = state.tsc_hz / 50000;
    uint64_t since = __rdtsc();
    for (;;) {
        bool waiting = false;
        const bool late = __rdtsc() - since > patience;
        for (unsigned v = 0; v < max_vps; ++v) {
            if (v == self || !(vps >> v & 1) || !vp_slots[v].created || !holds_older(v, generation)) continue;
            waiting = true;
            if (late) stop_vp(v), ++vp_counts.remote_kicks;
        }
        if (!waiting) return;
        if (late) since = __rdtsc();
        if (inside && self != ~0u && kvm_flush_lines[self].behind()) {
            const uint64_t now = kvm_tables_generation.load(std::memory_order_seq_cst);
            reload_cr3();
            kvm_flush_lines[self].seen.store(now, std::memory_order_seq_cst);
        }
        _mm_pause();
    }
}

// The IPI for a VP's wake vector: through this VP's local APIC from inside (the ICR, x2APIC: an in-kernel exit), an MSI
// from a host thread.
void send_vector(unsigned vp, unsigned vector) {
    if (resident()) {
        if (!my_apic().configured) apic_configure();
        wrmsr(msr_x2apic_icr, uint64_t{vp} << 32 | vector); // fixed, physical, edge
        return;
    }
    kvm_msi msi{};
    msi.address_lo = 0xFEE00000u | (vp << 12);
    msi.data = vector;
    ioctl(state.vm, KVM_SIGNAL_MSI, &msi);
}
void send_wake_vector(unsigned vp) { send_vector(vp, apic_wake_vector); }

// A VP after the first: its TSS, IST and run stacks in a block of its own given to the VM, its TSS in the GDT, and its
// vCPU set up as VP 0's (initialize), its APIC not the bootstrap one.
bool make_vp(unsigned vp) {
    vp_slot &s = vp_slots[vp];
    // How long KVM spins for a VP asleep at a hlt before its thread sleeps (its own default is 200 us). Several VPs sleep and wake
    // some 18000 times a second between them, most for less than that: none here. Tomb Raider's ridge on the Steam Deck, 15 W for
    // everything: the core threads 81, 71 and 62% busy instead of 83, 76 and 68, the pictures as many. KVM_HALT_POLL_US=n (a test switch).
    if (!many_vps.load()) {
        const char *us = test_env("KVM_HALT_POLL_US");
        kvm_enable_cap spin{};
        spin.cap = KVM_CAP_HALT_POLL;
        spin.args[0] = us ? std::strtoull(us, nullptr, 10) * 1000 : 0;
        if (ioctl(state.vm, KVM_ENABLE_CAP, &spin) < 0) std::fprintf(stderr, "[kvm] the kernel does not take a limit for its spinning at a hlt\n");
    }
    many_vps.store(true, std::memory_order_seq_cst);
    if (!s.block) {
        void *block = mmap(nullptr, vp_block_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (block == MAP_FAILED) return fail("mmap (a VP's stacks)");
        s.block = static_cast<uint8_t *>(block);
    }
    {
        tables_guard busy;
        if (!region_for(reinterpret_cast<uintptr_t>(s.block)) && !give_range(reinterpret_cast<uintptr_t>(s.block), vp_block_bytes, true, false))
            return false;
    }
    const auto put = [](uint8_t *at, uint64_t value) { std::memcpy(at, &value, sizeof value); };
    uint8_t *const tss = s.block;
    std::memset(tss, 0, vp_tss_bytes);
    put(tss + 36, reinterpret_cast<uintptr_t>(s.block + vp_tss_bytes + vp_ist1_bytes) - vp_made_as.ist_lift); // IST1
    put(tss + 44, reinterpret_cast<uintptr_t>(s.block + vp_tss_bytes + vp_ist1_bytes + vp_ist2_bytes) - vp_made_as.ist_lift); // IST2
    const uint16_t no_io_bitmap = 104;
    std::memcpy(tss + 102, &no_io_bitmap, sizeof no_io_bitmap);
    const auto t = reinterpret_cast<uintptr_t>(tss);
    put(state.arena + tss_selector(vp), 103 | ((t & 0xffffff) << 16) | (0x89ull << 40) | ((t & 0xff000000ull) << 32));
    put(state.arena + tss_selector(vp) + 8, t >> 32);

    s.fd = ioctl(state.vm, KVM_CREATE_VCPU, vp);
    if (s.fd < 0) return fail("KVM_CREATE_VCPU");
    s.run = static_cast<kvm_run *>(mmap(nullptr, state.run_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, s.fd, 0));
    if (s.run == MAP_FAILED) { s.run = nullptr; return fail("mmap kvm_run"); }
    // CPUID's initial APIC IDs this VP's (leaf 1 EBX[31:24], leaf 0Bh EDX).
    auto cpuid = vp_made_as.cpuid;
    for (uint32_t i = 0; i < cpuid.header.nent; ++i) {
        kvm_cpuid_entry2 &e = cpuid.entries[i];
        if (e.function == 1) e.ebx = (e.ebx & 0x00ffffffu) | vp << 24;
        if (e.function == 0xb || e.function == 0x1f) e.edx = vp;
    }
    if (ioctl(s.fd, KVM_SET_CPUID2, &cpuid) < 0) return fail("KVM_SET_CPUID2");
    uint64_t zero = 0;
    kvm_device_attr tsc{0, KVM_VCPU_TSC_CTRL, KVM_VCPU_TSC_OFFSET, reinterpret_cast<uint64_t>(&zero)};
    if (ioctl(s.fd, KVM_SET_DEVICE_ATTR, &tsc) < 0) return fail("KVM_VCPU_TSC_OFFSET");
    kvm_sregs sregs = vp_made_as.sregs;
    sregs.tr = {};
    sregs.tr.base = t; sregs.tr.limit = 103; sregs.tr.selector = static_cast<uint16_t>(tss_selector(vp)); sregs.tr.type = 0xb; sregs.tr.present = 1;
    if (ioctl(s.fd, KVM_SET_SREGS, &sregs) < 0) return fail("KVM_SET_SREGS");
    if (vp_made_as.xsave) {
        kvm_xcrs xcrs{};
        xcrs.nr_xcrs = 1; xcrs.xcrs[0].xcr = 0; xcrs.xcrs[0].value = vp_made_as.xcr0;
        if (ioctl(s.fd, KVM_SET_XCRS, &xcrs) < 0) return fail("KVM_SET_XCRS");
    }
    struct { kvm_msrs header; kvm_msr_entry entries[4]; } msrs{};
    msrs.header.nmsrs = 4;
    msrs.entries[0] = {0xC0000082, 0, reinterpret_cast<uint64_t>(&kvm_syscall)}; // LSTAR
    msrs.entries[1] = {0xC0000081, 0, (0x10ull << 48) | (0x08ull << 32)}; // STAR
    msrs.entries[2] = {0xC0000084, 0, 0}; // SFMASK
    msrs.entries[3] = {msr_apic_base, 0, 0xFEE00000ull | 0x800 | 0x400}; // enabled, x2APIC (not the bootstrap one)
    if (ioctl(s.fd, KVM_SET_MSRS, &msrs) != 4) return fail("KVM_SET_MSRS");
    // With the in-kernel APIC a vCPU after the first waits for INIT and SIPI (a PC's processors at reset): this one runs.
    kvm_mp_state runnable{KVM_MP_STATE_RUNNABLE};
    if (ioctl(s.fd, KVM_SET_MP_STATE, &runnable) < 0) return fail("KVM_SET_MP_STATE");
    kvm_flush_lines[vp].seen.store(kvm_tables_generation.load());
    s.created = true;
    return true;
}
} // namespace

bool prepare_vcpu_thread() {
    if (tl_vp != ~0u) return true;
    if (!state.initialized) return false;
    static std::mutex making;
    const std::lock_guard held(making);
    const unsigned vp = vps_bound.fetch_add(1);
    if (vp >= max_vps) {
        std::fprintf(stderr, "[kvm] more threads than the VM's %u VPs\n", max_vps);
        return false;
    }
    if (!install_kick() || !make_vp(vp)) return false;
    start_vp_watch();
    start_vp_profile();
    vp_slots[vp].tid = static_cast<pid_t>(syscall(SYS_gettid));
    tl_vp = vp;
    return true;
}
unsigned current_vp() { return tl_vp == ~0u ? 0 : tl_vp; }

bool counter_ready() { return state.tsc_hz != 0; }
uint64_t counter_hz() { return state.tsc_hz; }
uint64_t host_counter() { return __rdtsc(); }
void calibrate_counter_in_vm() {}

void vp_sleep() {
    vp_slot &s = own_slot();
    s.host_sleeping.store(true, std::memory_order_seq_cst);
    if (!s.host_woken.exchange(0, std::memory_order_seq_cst)) {
        timespec wait{}, *timeout = nullptr;
        bool due = false;
        if (const uint64_t d = s.deadline.load(std::memory_order_acquire); d && state.tsc_hz) {
            const uint64_t now = __rdtsc();
            if (now >= d) due = true;
            else {
                const uint64_t ns = std::min<uint64_t>(static_cast<uint64_t>(static_cast<unsigned __int128>(d - now) * 1000000000 / state.tsc_hz),
                                                       1000000000);
                wait = {static_cast<time_t>(ns / 1000000000), static_cast<long>(ns % 1000000000)};
                timeout = &wait;
            }
        }
        if (!due) syscall(SYS_futex, reinterpret_cast<uint32_t *>(&s.host_woken), FUTEX_WAIT_PRIVATE, 0, timeout, nullptr, 0);
        s.host_woken.exchange(0, std::memory_order_seq_cst); // (as resident_woke's)
    }
    s.host_sleeping.store(false, std::memory_order_release);
}
void vp_wake(unsigned vp) {
    if (vp >= max_vps) return;
    vp_slot &s = vp_slots[vp];
    s.host_woken.store(1, std::memory_order_seq_cst);
    if (s.host_sleeping.load(std::memory_order_seq_cst))
        syscall(SYS_futex, reinterpret_cast<uint32_t *>(&s.host_woken), FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
}
bool vp_kick(unsigned vp) {
    if (vp >= max_vps || !vp_slots[vp].created || (!apic.kick_handler && !vp_kick_fn)) return false;
    vp_slot &s = vp_slots[vp];
    // One not taken yet stands for this one too: whichever takes it looks at everything rung before.
    if (s.kick_pending.exchange(true, std::memory_order_acq_rel)) {
        ++apic.stats.kicks_joined;
        return true;
    }
    // The wake vector to the target's local APIC: its interrupt takes the kick (resident_wake_interrupt). A target outside
    // the VM takes it as it enters again.
    if (apic.kick_handler && vp_apics[vp].configured) {
        send_wake_vector(vp);
        return true;
    }
    ++apic.stats.kicks_by_host;
    stop_vp(vp);
    return true;
}
void vp_set_deadline(uint64_t counter) { own_slot().deadline.store(counter, std::memory_order_release); }
void set_vp_kick_handler(void (*fn)(void *, uint64_t), void *opaque) {
    vp_kick_opaque = opaque;
    vp_kick_fn = fn;
}
bool set_resident_kick_handler(timer_handler handler, void *opaque) {
    if (!state.initialized) return false;
    apic.kick_handler = handler;
    apic.kick_opaque = opaque;
    return true;
}

int run_on_host(int (*fn)(void *), void *context) {
    if (!resident()) return fn(context);
    host_function_request request{fn, context};
    return call_host_service(host_function_service, &request);
}
void note_progress() { progress_marks.fetch_add(1, std::memory_order_relaxed); }

bool register_allocations_while_running() {
    tables_guard busy;
    bool ignored{};
    return scan_maps(0, ignored);
}

void prepare_resident_vp() {
    if (resident() && (apic.handler || apic.wake_handler || apic.kick_handler) && !my_apic().configured) apic_configure();
}
bool resident_timer_ready() { return apic.handler != nullptr; }

void resident_idle_until_woken() {
    if (!resident()) { vp_sleep(); return; }
    vp_apic_state &a = my_apic();
    if (!a.configured) apic_configure();
    asm volatile("cli" ::: "memory");
    a.halted.store(true, std::memory_order_seq_cst);
    if (!a.woken.load(std::memory_order_seq_cst)) {
        ++apic.stats.halts;
        sleep_translations();
        asm volatile("sti; hlt" ::: "memory"); // STI's shadow: a pending interrupt is taken at the HLT
        asm volatile("cli" ::: "memory");
        wake_translations();
    }
    a.halted.store(false, std::memory_order_relaxed);
    asm volatile("sti" ::: "memory");
}
// Cleared by a locked exchange: the caller looks for work next, and with a plain store that look could pass the clear. Work and
// its wake coming between the two were then lost: the look saw none, the clear wiped the wake, and the VP slept on.
void resident_woke() { my_apic().woken.exchange(false, std::memory_order_seq_cst); }
void resident_wake_vp(unsigned vp) {
    if (vp >= max_vps) return;
    vp_apic_state &a = vp_apics[vp];
    a.woken.store(true, std::memory_order_seq_cst);
    // (Its own, from its timer's interrupt at the hlt: awake already.)
    if (!a.halted.load(std::memory_order_seq_cst) || (vp == tl_vp && resident())) return;
    ++apic.stats.wakes_requested;
    send_wake_vector(vp);
}

bool set_vp_guard_page(unsigned vp, unsigned index, void *pointer, vp_guard_handler handler, void *opaque) {
    const auto address = reinterpret_cast<uint64_t>(pointer);
    if (vp >= max_vps || index >= vp_guard_count || (address & (page - 1))) return false;
    tables_guard busy;
    vp_guard &g = vp_guards[vp][index];
    // The page it replaces opens.
    if (g.armed && g.page != address)
        if (uint64_t *leaf = existing_leaf(g.page)) __atomic_or_fetch(leaf, pte_writable, __ATOMIC_SEQ_CST);
    g = {address, handler, opaque, false, false};
    // Its own 4 KB entry where it is mapped already (a large page split), so arming it is one bit.
    if (address && region_for(address) && !leaf_for(address, false)) return false;
    if (address) vp_guards_used.store(true, std::memory_order_relaxed);
    return true;
}
bool protect_vp_guard(unsigned index) {
    if (index >= vp_guard_count) return false;
    const unsigned vp = vp_index();
    vp_guard &g = vp_guards[vp][index];
    if (!g.page) return false;
    g.wanted = true;
    if (g.armed) return true;
    uint64_t *leaf = existing_leaf(g.page);
    if (!leaf && region_for(g.page)) {
        tables_guard busy;
        leaf = leaf_for(g.page, false);
    }
    if (!leaf || !(*leaf & pte_present)) return true; // not mapped yet: armed at its fill
    __atomic_and_fetch(leaf, ~pte_writable, __ATOMIC_SEQ_CST);
    g.armed = true;
    ++vp_counts.guard_arms;
    // From its host side the VP's TLB still holds the page writable: flushed as it enters again.
    if (resident()) invlpg(g.page);
    else vp_slots[vp].flush_requested.store(true, std::memory_order_release);
    return true;
}
void unprotect_vp_guard(unsigned index) {
    if (index >= vp_guard_count) return;
    vp_guard &g = vp_guards[vp_index()][index];
    g.wanted = false;
    if (!g.armed) return;
    if (uint64_t *leaf = existing_leaf(g.page)) __atomic_or_fetch(leaf, pte_writable, __ATOMIC_SEQ_CST);
    g.armed = false;
    if (resident()) invlpg(g.page); // (from the host side, a store meeting the old translation is written again)
}

uint64_t vp_register(unsigned vp, unsigned n) {
    if (vp >= max_vps || n >= 16 || !vp_slots[vp].run) return 0;
    const kvm_regs &r = vp_slots[vp].run->s.regs.regs;
    const __u64 values[16] = {r.rax, r.rcx, r.rdx, r.rbx, r.rsp, r.rbp, r.rsi, r.rdi, r.r8, r.r9, r.r10, r.r11, r.r12, r.r13, r.r14, r.r15};
    return values[n];
}
void set_vp_register(unsigned vp, unsigned n, uint64_t value) {
    if (vp >= max_vps || n >= 16 || !vp_slots[vp].run) return;
    kvm_regs &r = vp_slots[vp].run->s.regs.regs;
    __u64 *slots[16] = {&r.rax, &r.rcx, &r.rdx, &r.rbx, &r.rsp, &r.rbp, &r.rsi, &r.rdi, &r.r8, &r.r9, &r.r10, &r.r11, &r.r12, &r.r13, &r.r14, &r.r15};
    *slots[n] = value;
    vp_slots[vp].run->kvm_dirty_regs |= KVM_SYNC_X86_REGS;
}

void hold_edits(bool on) {
    if (on) {
        __atomic_add_fetch(&tables_busy, 1, __ATOMIC_RELAXED);
        if (many_vps.load(std::memory_order_acquire)) tables_lock();
        return;
    }
    if (tables_owner.load(std::memory_order_relaxed) == this_thread_identity()) tables_unlock();
    __atomic_sub_fetch(&tables_busy, 1, __ATOMIC_RELAXED);
}

void window_used(const void *address, size_t bytes, uint32_t users, uint32_t me) {
    tables_guard busy;
    const auto begin = reinterpret_cast<uintptr_t>(address);
    window_user_vps[me & 31] = tl_vp == ~0u ? every_vp : 1u << tl_vp;
    uint32_t vps = 0;
    for (unsigned n = 0; n < 32; ++n)
        if (users >> n & 1) vps |= window_user_vps[n];
    unsigned i = 0;
    while (i < windows_known && windows[i].begin != begin) ++i;
    if (i == windows.size()) return; // (not known: every VP's)
    if (i == windows_known) {
        for (window_users &w : windows) // (one that was there before it, let go since)
            if (w.begin < begin + bytes && begin < w.end) w = {};
        windows[i] = {begin, begin + bytes, 0}, ++windows_known;
    }
    windows[i].vps = vps;
    // What this VP's TLB holds of the window from before (only a walk ahead of its code can have put it there) goes.
    if (!(users >> (me & 31) & 1)) return;
    if (resident()) reload_cr3();
    else if (tl_vp != ~0u) vp_slots[tl_vp].flush_requested.store(true, std::memory_order_release);
}

vp_stats get_vp_stats() {
    return {vp_counts.remote_invalidations.load(), vp_counts.remote_alone.load(), vp_counts.remote_kicks.load(),
            vp_counts.entry_flushes.load(), vp_counts.guard_faults.load(), vp_counts.guard_arms.load(), vp_counts.host_flushes.load()};
}
}
