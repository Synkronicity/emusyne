#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <new>
#include "../resident/host_service_ids.h"
#include <psapi.h>
#include <winhvplatform.h>
#include "whp_runtime.h"
#include "whp_heap_memory.h"
#include "whp_code_memory.h"
#include "whp_stage1.h"
#include "whp_profile_stack.h"
#include "helpers/console_diagnostics.h"
#include "helpers/test_env.h"
#include "helpers/wall_stamp.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <chrono>
#include <string>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>
#include <cpuid.h>
#include <x86intrin.h>

extern "C" {
__attribute__((weak)) volatile unsigned char x86_guest_ts = 0;
}

namespace whp {
bool capture_environment();
bool attach_crt_thread();
bool install_stdio_service();
bool install_time_service();
bool install_sync_service();
bool install_allocation_redirects();
bool install_exception_dispatch();
bool install_lifetime_service();
extern "C" void whp_guest_entry();
extern "C" void whp_payload_return();
extern "C" void whp_page_fault();
// The entries for a CPU without AVX (whp_avx false): no YMM state to keep, none of its instructions.
extern "C" void whp_page_fault_sse();
extern "C" void whp_general_protection_sse();
extern "C" void whp_timer_interrupt_sse();
extern "C" void whp_wake_interrupt_sse();
extern "C" void whp_divide_error_sse();
extern "C" void whp_debug_trap_sse();
extern "C" void whp_x87_error_sse();
extern "C" void whp_device_not_available_sse();
extern "C" void whp_simd_error_sse();
extern "C" void whp_divide_error();
extern "C" void whp_general_protection();
extern "C" void whp_debug_trap();
extern "C" void whp_x87_error();
extern "C" void whp_simd_error();
extern "C" void whp_device_not_available();
extern "C" void whp_unhandled();
extern "C" void whp_timer_interrupt();
extern "C" void whp_wake_interrupt();
extern "C" void whp_spurious_interrupt();
extern "C" void whp_flush_interrupt();
extern "C" void whp_service_exit();
extern "C" void whp_service_return();
extern "C" void whp_service_return_flush();
extern "C" int whp_host_call(unsigned id, void *request);

namespace {
constexpr size_t pool_bytes = 64ull << 20;
constexpr size_t arena_bytes = 4ull << 20;
struct span {
    uintptr_t address{};
    size_t bytes{};
    uint64_t physical{};
    bool writable{}, executable{};
};
struct runtime {
    WHV_PARTITION_HANDLE partition{};
    bool vp{}, initialized{}, running{};
    bool large_backing{true};
    DWORD owner{}; bool thread_attached{};
    unsigned char *pool{}, *arena{};
    uint64_t next_physical{0x01000000};
    std::array<span, 4096> spans{};
    size_t span_count{};
    stage1_tables tables{};
    void *fault_opaque{};
    fault_handler fault{};
    struct fault_snapshot {
        std::array<uint64_t, 16> gpr{};
        uint64_t pc{}, flags{}, error{}, address{};
    };
    std::array<host_service_handler, 32> services{};
    uint64_t entries{}, faults{}, services_called{}, mappings{}, fills{}, fill_bytes{};
    // Calls by service id (the report's).
    std::array<std::atomic<uint64_t>, 64> calls_by_service{}, ticks_by_service{};
    std::array<std::atomic<uint64_t>, 16> service_ticks{}, service_calls{}; // by VP
    std::atomic<uint64_t> remote_invalidations{}, remote_invalidations_alone{}; // alone: no other VP awake to stop
    std::atomic<uint64_t> flushed_inside{}, flushes_sent{}; // edits every VP saw by its flush vector; the vectors sent
    std::atomic<uint64_t> edits_of_windows{}, edits_of_all{}; // edits that concern a window's users alone; every VP
    std::atomic<uint64_t> entry_flushes{};
    uint64_t service_flushes{};
} state;

// Several VPs: each thread that enters runs on a VP of its own, the first to enter on VP 0. A VP after the first has
// stacks of its own (IST1, IST2 and the run stack) and a TSS of its own; the GDT, the IDT, the page tables and the
// services are the partition's. A thread is bound to its VP before it first enters (prepare_vcpu_thread for the
// threads that enter while another VP runs: memory is registered only while none runs).
constexpr size_t vp_stacks_bytes = 4ull << 20;
thread_local unsigned tl_vp = ~0u;
unsigned this_vp() { return tl_vp == ~0u ? 0 : tl_vp; }
struct vp_slot {
    bool created{};
    unsigned char *stacks{};
    std::atomic<bool> running{};
    // Its sleeps (vp_sleep: on its event, until woken or its deadline) and kicks (a cancel, its handler run before it
    // enters again). A wake that comes first ends the next sleep at once; kicks coalesce.
    HANDLE event{};
    std::atomic<bool> woken{}, sleeping{}, kick_pending{}, snapshot_pending{}, kick_deferred{};
    // A flush its own host side asked for (its guard armed from there); one put off to its next interrupt (stopped at
    // a hlt, sti's shadow not to be broken).
    std::atomic<bool> flush_requested{}, flush_on_wake{};
    // Asleep at a hlt: it runs nothing, so another VP's edit of the tables neither stops nor waits for it; it looks at the
    // tables' generation as it wakes (wake_translations), before anything else.
    std::atomic<bool> sleeps_at_hlt{};
    // Where its host side is (a source line; a stall's diagnosis).
    std::atomic<uint32_t> host_at{};
    std::atomic<uint64_t> deadline{};
    // The host service it is in (id + 1, 0 none) and its request's first word (a host call's function): a stall's
    // diagnosis.
    std::atomic<uint64_t> in_service{}, service_word{};
};
// The tables' generation each VP's TLB was last flushed at, by the VP itself or its thread's run loop (whp_flush_interrupt
// writes it: a line of 64 bytes each), and the newest one it must have: an edit of a window that only some VPs use concerns
// those (window_used).
}
struct alignas(64) flush_line {
    std::atomic<uint64_t> seen{}, needed{};
    bool behind() const { return needed.load(std::memory_order_seq_cst) > seen.load(std::memory_order_seq_cst); }
};
static_assert(sizeof(flush_line) == 64);
extern "C" {
flush_line whp_flush_lines[max_vps];
const std::atomic<uint64_t> *whp_tables_generation = state.tables.generation_at();
volatile uint32_t *whp_apic_page{}; // null: x2APIC
}
namespace {
// The calling thread's slot: its VP's, or for a host thread outside the VM one of its own (never the first VP's).
vp_slot &own_slot();
void (*vp_kick_fn)(void *, uint64_t){};
void *vp_kick_opaque{};
std::array<vp_slot, max_vps> vp_slots{};
vp_slot &own_slot() {
    if (tl_vp != ~0u) return vp_slots[tl_vp];
    static thread_local vp_slot host_thread_slot;
    return host_thread_slot;
}
std::atomic<unsigned> vps_bound{1}; // VP 0 is the entering thread's, the ones prepared beforehand from 1
std::atomic<bool> vp0_taken{};
// Memory registration (spans, guest-physical addresses, the page tables) from several host threads at once: the
// workers set themselves up together. Host-only (registration refuses while a VP runs); nested calls take it again.
std::recursive_mutex registration_lock;
// The thread's TLS vector and its block of the image's TLS as last registered: the loader moves the vector (every
// thread's) when it loads a module with TLS of its own, also after the thread was set up for the VM.
thread_local uintptr_t tl_tls_vector{}, tl_tls_block{};
size_t image_tls_index{~size_t{0}}, image_tls_bytes{};
// Registration while a VP runs, from a thread about to enter (its moved TLS): new entries only.
thread_local bool tl_register_while_running{};
std::atomic<unsigned> vps_running{0};
uint64_t vp_cr4{};
thread_local bool tl_thread_attached{};
// A fault being delivered, each VP's own (the fault path runs on the faulting VP's thread, in the VM).
struct fault_state {
    runtime::fault_snapshot last_fault{};
    bool has_fault{}, last_fault_handled{}, in_fault{};
};
thread_local fault_state tl_fault{};
uintptr_t tss_of(unsigned vp) { return reinterpret_cast<uintptr_t>(state.arena + 0x2000 + 0x80 * vp); }
uint64_t run_stack_of(unsigned vp) {
    return vp ? reinterpret_cast<uintptr_t>(vp_slots[vp].stacks + vp_stacks_bytes) - 8
              : reinterpret_cast<uintptr_t>(state.arena + arena_bytes) - 8;
}
uint64_t vm_generation{};
volatile uint64_t progress_marks{};
void forget_vm();
uint64_t backing_physical(uintptr_t address, size_t bytes) {
    constexpr uint64_t large_mask = (1ull << 21) - 1;
    return state.next_physical + (state.large_backing && bytes > large_mask
        ? ((address - state.next_physical) & large_mask) : 0);
}

struct resident_profile {
    bool configured{}, stacks{};
    FILE *file{}, *frames{}, *services{};
    struct service_totals { uint64_t count{}, host_ns{}, max_host_ns{}; };
    std::array<service_totals, 32> service_frame{};
    uint64_t first{}, last{UINT64_MAX}, samples{};
    DWORD period{10};
    void configure() {
        if (configured) return;
        configured = true;
        if (const char *value = std::getenv("WHP_PROFILE_STACKS")) stacks = std::strcmp(value, "1") == 0;
        const char *path = std::getenv("WHP_PROFILE_CSV");
        if (const char *v = std::getenv("WHP_PROFILE_FIRST_FRAME")) first = std::strtoull(v, nullptr, 10);
        if (const char *v = std::getenv("WHP_PROFILE_LAST_FRAME")) last = std::strtoull(v, nullptr, 10);
        if (const char *v = std::getenv("WHP_PROFILE_PERIOD_MS")) {
            const unsigned long ms = std::strtoul(v, nullptr, 10);
            period = ms ? static_cast<DWORD>(ms) : 1;
            // Threadpool timers tick at the system timer resolution (~15.6 ms by default).
            if (period < 16)
                if (HMODULE winmm = LoadLibraryW(L"winmm.dll"))
                    if (auto begin = reinterpret_cast<UINT(WINAPI *)(UINT)>(
                            reinterpret_cast<void *>(GetProcAddress(winmm, "timeBeginPeriod"))))
                        begin(1);
        }
        if (path && *path) {
            file = std::fopen(path, "w");
            if (!file) std::fprintf(stderr, "[whp-profile] cannot open %s\n", path);
            else {
                std::fprintf(file, "# image_base=0x%llx period_ms=%lu; wall-time cancellation samples, not on-core CPU samples\n",
                    (unsigned long long)reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)), (unsigned long)period);
                std::fprintf(file, "frame,rip,rsp,in_fault,unix_ns%s\n", stacks ? ",stack_stop,stack_rips" : "");
            }
        }
        if (const char *stats = std::getenv("WHP_PROFILE_STATS_CSV"); stats && *stats) {
            frames = std::fopen(stats, "w");
            services = std::fopen((std::string(stats) + ".services.csv").c_str(), "w");
            if (!frames || !services) {
                std::fprintf(stderr, "[whp-profile] cannot open frame/service stats for %s\n", stats);
                if (frames) std::fclose(frames);
                if (services) std::fclose(services);
                frames = services = nullptr;
            } else {
                std::fprintf(frames, "frame,completed,result,resident_faults,mapped_pages,host_services,table_bytes_added,vp_loop_wall_ns\n");
                std::fprintf(services, "frame,service_id,count,host_ns,max_host_ns\n");
            }
        }
    }

    bool enabled(uint64_t frame) const { return file && frame >= first && frame < last; }
    bool stats_enabled(uint64_t frame) const { return frames && frame >= first && frame < last; }
    void close() {
        if (file) { std::fclose(file); std::fprintf(stderr, "[whp-profile] samples=%llu\n", (unsigned long long)samples); }
        if (frames) std::fclose(frames);
        if (services) std::fclose(services);
        *this = {};
    }
} profile;
uint64_t profile_now_ns() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()) .count());
}

struct frame_measurement {
    bool active{}, completed{};
    int result{};
    uint64_t frame{}, faults{}, mappings{}, services{}, table_bytes{}, started{};
    frame_measurement() : active(profile.stats_enabled(state.entries)) {
        if (!active) return;
        frame = state.entries; faults = state.faults; mappings = state.mappings;
        services = state.services_called; table_bytes = state.tables.used_bytes();
        profile.service_frame = {};
        started = profile_now_ns();
    }

    void note_service(size_t id, uint64_t start) {
        if (!active) return;
        const uint64_t elapsed = profile_now_ns() - start;
        auto &totals = profile.service_frame[id];
        ++totals.count; totals.host_ns += elapsed;
        if (elapsed > totals.max_host_ns) totals.max_host_ns = elapsed;
    }

    ~frame_measurement() {
        if (!active) return;
        const uint64_t elapsed = profile_now_ns() - started;
        std::fprintf(profile.frames, "%llu,%u,%d,%llu,%llu,%llu,%llu,%llu\n",
            (unsigned long long)frame, unsigned(completed), result,
            (unsigned long long)(state.faults - faults),
            (unsigned long long)(state.mappings - mappings),
            (unsigned long long)(state.services_called - services),
            (unsigned long long)(state.tables.used_bytes() - table_bytes),
            (unsigned long long)elapsed);
        for (size_t id = 0; id < profile.service_frame.size(); ++id) {
            const auto &totals = profile.service_frame[id];
            if (totals.count) std::fprintf(profile.services, "%llu,%zu,%llu,%llu,%llu\n",
                (unsigned long long)frame, id, (unsigned long long)totals.count,
                (unsigned long long)totals.host_ns, (unsigned long long)totals.max_host_ns);
        }
    }
};
bool ok(HRESULT rc, const char *operation) {
    if (SUCCEEDED(rc)) return true;
    std::fprintf(stderr, "[whp] %s failed: HRESULT=%08lx\n", operation, static_cast<unsigned long>(rc));
    return false;
}

bool set_scalar(WHV_REGISTER_NAME name, uint64_t value) {
    WHV_REGISTER_VALUE v{}; v.Reg64 = value;
    return ok(WHvSetVirtualProcessorRegisters(state.partition, this_vp(), &name, 1, &v), "set register");
}

bool set_segment(WHV_REGISTER_NAME name, uint64_t base, uint32_t limit, uint16_t selector, uint16_t attributes) {
    WHV_REGISTER_VALUE v{};
    v.Segment.Base = base; v.Segment.Limit = limit;
    v.Segment.Selector = selector; v.Segment.Attributes = attributes;
    return ok(WHvSetVirtualProcessorRegisters(state.partition, this_vp(), &name, 1, &v), "set segment");
}

bool set_table(WHV_REGISTER_NAME name, uint64_t base, uint16_t limit) {
    WHV_REGISTER_VALUE v{}; v.Table.Base = base; v.Table.Limit = limit;
    return ok(WHvSetVirtualProcessorRegisters(state.partition, this_vp(), &name, 1, &v), "set table");
}

bool range(uintptr_t address, size_t bytes) {
    return bytes && !((address | bytes) & 4095) && address < (1ull << 47) && bytes <= (1ull << 47) - address;
}

const span *find_span(uintptr_t address, size_t bytes) {
    if (!bytes) return nullptr;
    for (size_t i = 0; i != state.span_count; ++i) {
        const auto &s = state.spans[i];
        if (address >= s.address && address - s.address < s.bytes && bytes <= s.bytes - (address - s.address))
            return &s;
    }
    return nullptr;
}
#pragma pack(push, 1)
struct idt_gate { uint16_t lo, selector; uint8_t ist, attr; uint16_t mid; uint32_t hi, zero; };
#pragma pack(pop)
static_assert(sizeof(idt_gate) == 16);
void gate(unsigned vector, const void *handler, uint8_t ist = 1) {
    const auto address = reinterpret_cast<uintptr_t>(handler);
    const idt_gate value{uint16_t(address), 8, ist, 0x8e, uint16_t(address >> 16), uint32_t(address >> 32), 0};
    std::memcpy(state.arena + 0x1000 + vector * sizeof(value), &value, sizeof(value));
}

// MONITORX/MWAITX: the store itself wakes the waiter, with no VM exit.
constexpr unsigned dynamic_service = host_memory::service_id::dynamic;
struct dynamic_timer_state {
    alignas(64) volatile uint64_t target{};
    alignas(64) volatile LONG fired{};
    volatile LONG stop{};
    int64_t offset{};
    uint64_t hz{};
    bool mwaitx{};
    volatile bool guest_calibrated{};
    // The guest's calibration, printed from the host (shutdown): guest code may not reach the C
    // runtime (a smoke's VM maps only itself).
    struct { int64_t offset, register_offset; uint64_t span; bool unreported; } calibration{};
    HANDLE thread{};
    timer_handler handler{};
    void *opaque{};
    uint64_t grace{};
    uint64_t stops{}, handled{}, stale{}, waits{};
} dynamic;
// The local APIC register page relocated to the top of the VP's guest-physical space, 36 bits:
// the hypervisor rejects an APIC base at 64 GB.
constexpr uint64_t apic_physical = (1ull << 36) - 4096;
constexpr unsigned apic_timer_vector = 0xF0, apic_wake_vector = 0xF1, apic_flush_vector = 0xF2, apic_spurious_vector = 0xFF;
struct resident_timer_state {
    volatile uint32_t *regs{}; // (in x2APIC mode only a sign that there is an APIC: its registers are MSRs)
    bool x2{};
    uint64_t apic_hz{};
    uint64_t ticks_per_counter32{};
    timer_handler handler{};
    void *opaque{};
    timer_handler wake_handler{};
    void *wake_opaque{};
    timer_handler kick_handler{};
    void *kick_opaque{};
    bool configured{};
    volatile uint64_t armed{};
    volatile uint64_t nap_until{};
    resident_timer_stats stats{};
} apic;
// Each VP's own local APIC timer and waits (the registers' page is each VP's own APIC at the same address): its
// arm, nap, configuration, and its wake (sticky; halted says an IPI is needed to end its HLT).
struct vp_apic_state {
    bool configured{};
    // armed: the deadline the APIC's one-shot holds (0 none); wanted: the one asked for (0 none). A later deadline
    // leaves an earlier arm alone (each arm is a hypervisor intercept: the 360 board re-arms at each SMT slice, some
    // 90 thousand times a second a core); that interrupt, early, arms for the wanted one and goes no further.
    volatile uint64_t armed{}, nap_until{}, wanted{};
    std::atomic<bool> woken{}, halted{};
    uint32_t icr_high{~0u}; // the destination its ICR's high half holds (send_wake_vector)
};
std::array<vp_apic_state, max_vps> vp_apics{};
// A register of this VP's local APIC, by its offset in the page. Each write is a hypervisor intercept. As an MSR (x2APIC, its
// number the offset's) the hypervisor takes the value from the registers; through the page it takes a nested page fault, walks the
// tables to the instruction and emulates it: 4.5 us each on a Zen 2 (2026-12-23: a tenth of the 360's cores' time in all).
inline void apic_write(unsigned offset, uint32_t value, uint32_t high = 0) {
    if (apic.x2) asm volatile("wrmsr" :: "c"(0x800u + (offset >> 4)), "a"(value), "d"(high) : "memory");
    else apic.regs[offset / 4] = value;
}
// Per VP: guard faults taken (armed), stale ones retried, arms, disarms (WHP_GUARD_STATS=1 prints them every 5 s).
struct vp_guard_counts { std::atomic<uint64_t> faults{}, stale{}, arms{}, disarms{}, host_arms{}; };
std::array<vp_guard_counts, max_vps> vp_guard_stats{};
void program_service_timer(uint64_t compare);
vp_apic_state &my_apic();
// A vector from this VP to another through its local APIC. Each write of an APIC register is an intercept, so
// the high half (the destination's APIC ID: its VP index) only where it changes.
void send_vector(unsigned vp, unsigned vector) {
    uint64_t flags;
    asm volatile("pushfq; popq %0; cli" : "=r"(flags)::"memory");
    if (vp_apic_state &a = my_apic(); !apic.x2 && a.icr_high != vp << 24) apic_write(0x310, a.icr_high = vp << 24);
    apic_write(0x300, vector | 0x4000, vp); // ICR: fixed, physical, assert (x2APIC's in one, the destination its high half)
    if (flags & 0x200) asm volatile("sti" ::: "memory");
}
void send_wake_vector(unsigned vp) { send_vector(vp, apic_wake_vector); }
vp_apic_state &my_apic() {
    if (tl_vp != ~0u) return vp_apics[tl_vp];
    static thread_local vp_apic_state host_thread_apic; // a host thread's: never armed (resident() is false there)
    return host_thread_apic;
}
int tables_busy = 0;
struct tables_guard {
    tables_guard() { __atomic_add_fetch(&tables_busy, 1, __ATOMIC_RELAXED); asm volatile("" ::: "memory"); }
    ~tables_guard() { asm volatile("" ::: "memory"); __atomic_sub_fetch(&tables_busy, 1, __ATOMIC_RELAXED); }
};
struct guard_state {
    uint64_t page{};
    checkpoint_handler handler{};
    void *opaque{};
    volatile bool armed{};
    // Wanted protected. Armed and not wanted: its next store opens it (a late open). Wanted and
    // not armed: armed once its page is mapped (a fill, or the next entry).
    bool wanted{};
    uint64_t arms{}, hits{}, late_opens{};
};
guard_state guards[guard_pages];
bool deliver_fault(fault_context &context);
// The FPU guard's store: the fault handler's, as #NM.
bool fpu_guard_fault(void *, uint64_t, fault_context &context) {
    context.error = fault_context::fpu_guard;
    return deliver_fault(context);
}
struct wait_request { uint64_t counter; uint64_t host; uint32_t calibrate; };
uint64_t host_to_guest(uint64_t host) { return host + static_cast<uint64_t>(dynamic.offset); }

__attribute__((target("mwaitx")))
void monitor_wait(const volatile uint64_t *word, uint64_t seen, uint64_t ticks) {
    _mm_monitorx(const_cast<uint64_t *>(word), 0, 0);
    if (*word != seen) return;
    // ECX bit 1 enables the EBX timeout, counted at the TSC rate; EAX 0 asks for C1.
    _mm_mwaitx(2, 0, static_cast<unsigned>(std::min<uint64_t>(ticks, 0xffffffffu)));
}

void wait_for_change(const volatile uint64_t *word, uint64_t seen, uint64_t ticks) {
    if (dynamic.mwaitx) { monitor_wait(word, seen, ticks); return; }
    const uint64_t end = __rdtsc() + ticks;
    const uint64_t coarse = dynamic.hz / 400;
    while (*word == seen) {
        const uint64_t now = __rdtsc();
        if (now >= end) return;
        if (end - now > coarse) SwitchToThread();
        else _mm_pause();
    }
}

// Waitable timers wake 0.5-1.5 ms late.
void host_wait_until(uint64_t counter) {
    static volatile uint64_t never_written{};
    static thread_local HANDLE coarse{};
    for (;;) {
        const uint64_t now = host_to_guest(__rdtsc());
        if (now >= counter) return;
        const uint64_t remaining = counter - now, margin = dynamic.hz / 500;
        if (remaining > margin) {
            if (!coarse) coarse = CreateWaitableTimerExW(nullptr, nullptr,
                CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>(
                static_cast<unsigned __int128>(remaining - margin) * 10'000'000 / dynamic.hz);
            if (coarse && due.QuadPart < 0 && SetWaitableTimer(coarse, &due, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(coarse, INFINITE);
                continue;
            }
        }
        wait_for_change(&never_written, 0, std::min(remaining, margin));
    }
}

DWORD WINAPI dynamic_timer_thread(void *) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    const uint64_t idle = std::max<uint64_t>(1, dynamic.hz / 1000);
    while (!dynamic.stop) {
        const uint64_t target = dynamic.target;
        if (!target || dynamic.fired) { wait_for_change(&dynamic.target, target, idle); continue; }
        const uint64_t now = host_to_guest(__rdtsc()), due = target + dynamic.grace;
        if (now < due) { wait_for_change(&dynamic.target, target, due - now); continue; }
        if (InterlockedCompareExchange64(reinterpret_cast<volatile LONG64 *>(&dynamic.target), 0,
                static_cast<LONG64>(target)) != static_cast<LONG64>(target)) continue;
        InterlockedExchange(&dynamic.fired, 1);
        ++dynamic.stops;
        WHvCancelRunVirtualProcessor(state.partition, 0, 0);
    }
    return 0;
}

int dynamic_wait_invoke(void *, void *request) noexcept {
    auto &r = *static_cast<wait_request *>(request);
    if (r.calibrate) { r.host = __rdtsc(); return 0; }
    ++dynamic.waits;
    dynamic.target = 0;
    host_wait_until(static_cast<wait_request *>(request)->counter);
    return 0;
}

bool calibrate_counter() {
    unsigned a, b, c, d;
    if (!__get_cpuid(0x80000007, &a, &b, &c, &d) || !(d & (1u << 8))) {
        std::fprintf(stderr, "[whp-hybrid] the TSC is not invariant\n");
        return false;
    }
    dynamic.mwaitx = __get_cpuid(0x80000001, &a, &b, &c, &d) && (c & (1u << 29));
    LARGE_INTEGER frequency{}, q0{}, q1{};
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&q0);
    const uint64_t t0 = __rdtsc();
    Sleep(100);
    QueryPerformanceCounter(&q1);
    const uint64_t t1 = __rdtsc();
    dynamic.hz = static_cast<uint64_t>(static_cast<unsigned __int128>(t1 - t0) *
        static_cast<uint64_t>(frequency.QuadPart) / static_cast<uint64_t>(q1.QuadPart - q0.QuadPart));
    // The stopped VP's TSC register is the counter its RDTSC reads.
    WHV_REGISTER_NAME name = WHvX64RegisterTsc;
    WHV_REGISTER_VALUE value{};
    const uint64_t before = __rdtsc();
    if (!ok(WHvGetVirtualProcessorRegisters(state.partition, 0, &name, 1, &value), "read VP TSC"))
        return false;
    const uint64_t after = __rdtsc();
    dynamic.offset = static_cast<int64_t>(value.Reg64 - (before / 2 + after / 2));
    uint64_t grace_us = 20;
    if (const char *value = test_env("WHP_DYNAMIC_GRACE_US")) grace_us = std::strtoull(value, nullptr, 10);
    dynamic.grace = dynamic.hz * grace_us / 1'000'000;
    if (console_diagnostics)
        std::fprintf(stderr, "[whp-hybrid] counter=TSC %.6f MHz offset=%lld wait=%s grace=%llu us\n",
                     dynamic.hz / 1e6, static_cast<long long>(dynamic.offset),
                     dynamic.mwaitx ? "mwaitx" : "spin", static_cast<unsigned long long>(grace_us));
    return dynamic.hz != 0;
}
}

// The VPs' counter (their RDTSC) as a host thread reads it, and its rate: measured once on the host, before a VP runs.
bool counter_ready() { return dynamic.hz || (state.initialized && calibrate_counter()); }
uint64_t counter_hz() { return dynamic.hz; }
uint64_t host_counter() { return host_to_guest(__rdtsc()); }
// The offset measured from inside the VM, once: what a VP's RDTSC returns need not match its stopped TSC register
// (calibrate_counter's), and host threads read the counter through the offset. The host's counter read across a
// host call, the tightest of eight.
void calibrate_counter_in_vm() {
    static std::atomic<bool> done{};
    if (done.load(std::memory_order_acquire) || !resident() || !dynamic.hz) return;
    int64_t best_offset = dynamic.offset;
    uint64_t best_span = ~uint64_t{0};
    for (int attempt = 0; attempt < 8; ++attempt) {
        uint64_t host = 0;
        const uint64_t before = __rdtsc();
        if (run_on_host(+[](void *p) {
                *static_cast<uint64_t *>(p) = __rdtsc();
                return 0;
            }, &host) < 0)
            return;
        const uint64_t after = __rdtsc();
        if (after - before < best_span) {
            best_span = after - before;
            best_offset = static_cast<int64_t>(before / 2 + after / 2 - host);
        }
    }
    dynamic.offset = best_offset;
    done.store(true, std::memory_order_release);
}

// Other VPs' TLBs after a present entry lost a right (stage1_tables::remote_invalidate): each running VP flushes at the flush
// vector, inside the VM, and notes the generation. One that has not within some 20 us (its interrupts off, or no APIC on yet) is
// stopped until it enters again with the tables' generation, which reloads its CR3. A cancel stops it whatever it runs (a
// handler with interrupts off included); asked again until it is seen, in case one came before its run began.
// (Every VP had been stopped for every edit: two exits and entries on each, some thousand times a second on the 360's.)
namespace {
// Whether a VP may still use a translation older than the tables' `generation`: it runs, awake, and has not flushed since.
bool holds_older(unsigned vp, uint64_t generation) {
    const vp_slot &s = vp_slots[vp];
    return s.running.load(std::memory_order_seq_cst) && whp_flush_lines[vp].seen.load(std::memory_order_seq_cst) < generation &&
           !s.sleeps_at_hlt.load(std::memory_order_seq_cst);
}
struct edit { uint64_t generation; uint32_t vps; };
int host_remote_invalidate(void *opaque) {
    const auto [generation, vps] = *static_cast<const edit *>(opaque);
    const unsigned self = tl_vp;
    for (unsigned round = 0;; ++round) {
        bool waiting = false;
        for (unsigned v = 0; v < max_vps; ++v) {
            if (v == self || !(vps >> v & 1) || !holds_older(v, generation)) continue;
            waiting = true;
            if (round % 64 == 0) WHvCancelRunVirtualProcessor(state.partition, v, 0);
        }
        if (!waiting) break;
        YieldProcessor();
    }
    ++state.remote_invalidations;
    return 0;
}
}
// This thread's VM side holds the tables' lock (the VP was stopped inside an edit): its host side must not take it.
bool own_vm_side_holds_tables() {
    return state.tables.lock_owner() == reinterpret_cast<uint64_t>(NtCurrentTeb());
}
// Inside the VM, after the tables' lock is released: a kick deferred meanwhile goes to the host now (a host call
// exits; the run loop takes the pending kick before it enters again).
int host_nothing(void *) { return 0; }
void after_tables_release() {
    if (tl_vp == ~0u || !vp_slots[tl_vp].kick_deferred.exchange(false, std::memory_order_acq_rel)) return;
    run_on_host(&host_nothing, nullptr);
}

inline void flush_this_tlb() {
    uint64_t root;
    asm volatile("mov %%cr3, %0\n\tmov %0, %%cr3" : "=&r"(root) : : "memory");
}
// This VP waits for the tables' lock, its interrupts off: it flushes itself for the holder's edit.
void flush_while_waiting() {
    if (tl_vp == ~0u || !whp_flush_lines[tl_vp].behind()) return;
    const uint64_t generation = state.tables.generation(); // (read before the flush: an edit after it asks again)
    flush_this_tlb();
    whp_flush_lines[tl_vp].seen.store(generation, std::memory_order_seq_cst);
}
// The flush vector to each VP that may hold an older translation: whether all have flushed in time.
bool flush_inside(uint64_t generation, uint32_t vps) {
    // WHP_FLUSH_BY_STOP=1 (a test switch): every VP stopped, as before 2026-12-24.
    static const bool by_stop = test_env("WHP_FLUSH_BY_STOP") != nullptr;
    const bool inside = resident();
    if (by_stop || !apic.regs || !dynamic.hz || (inside && (tl_vp == ~0u || !vp_apics[tl_vp].configured))) return false;
    bool all = true;
    for (unsigned v = 0; v < max_vps; ++v) {
        if (v == tl_vp || !(vps >> v & 1) || !holds_older(v, generation)) continue;
        if (!vp_apics[v].configured) { all = false; continue; }
        if (inside) send_vector(v, apic_flush_vector);
        else {
            WHV_INTERRUPT_CONTROL flush{};
            flush.Type = WHvX64InterruptTypeFixed;
            flush.DestinationMode = WHvX64InterruptDestinationModePhysical;
            flush.TriggerMode = WHvX64InterruptTriggerModeEdge;
            flush.Destination = v;
            flush.Vector = apic_flush_vector;
            WHvRequestInterrupt(state.partition, &flush, sizeof flush);
        }
        ++state.flushes_sent;
    }
    if (!all) return false;
    for (const uint64_t since = __rdtsc(), patience = dynamic.hz / 50000;;) {
        bool waiting = false;
        for (unsigned v = 0; v < max_vps && !waiting; ++v) waiting = v != tl_vp && (vps >> v & 1) && holds_older(v, generation);
        if (!waiting) break;
        if (__rdtsc() - since > patience) return false;
        YieldProcessor();
    }
    ++state.flushed_inside;
    return true;
}

// The guest's windows and the VPs that have used each (window_used), under the tables' lock. A guest thread's window is its own
// VP's alone; with none named, a range is every VP's.
constexpr uint32_t every_vp = ~0u;
struct window_users {
    uint64_t begin{}, end{};
    uint32_t vps{};
};
std::array<window_users, 72> windows{};
unsigned windows_known{}, windows_last{};
std::array<uint32_t, 32> window_user_vps{}; // the VP of each user that has called
uint32_t vps_using(uint64_t va, size_t bytes) {
    const auto holds = [&](const window_users &w) { return va >= w.begin && va + bytes <= w.end; };
    if (windows_last < windows_known && holds(windows[windows_last])) return windows[windows_last].vps;
    for (unsigned i = 0; i < windows_known; ++i)
        if (holds(windows[i])) return windows_last = i, windows[i].vps;
    return every_vp;
}

void remote_invalidate(uint64_t generation, uint32_t vps) {
    ++(vps == every_vp ? state.edits_of_all : state.edits_of_windows);
    // Each VP it concerns told first what it must have: one asleep, or outside its run, looks at that as it wakes or enters. An
    // editor inside invalidated its own as it went.
    for (unsigned v = 0; v < max_vps; ++v) {
        if (!(vps >> v & 1) || (v == tl_vp && resident())) continue;
        auto &needed = whp_flush_lines[v].needed;
        for (uint64_t was = needed.load(std::memory_order_relaxed); was < generation && !needed.compare_exchange_weak(was, generation, std::memory_order_seq_cst);) {}
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    // Only this VP (or none) running: nothing else holds a translation.
    const unsigned running = vps_running.load(std::memory_order_seq_cst);
    if (!running || (running == 1 && tl_vp != ~0u && vp_slots[tl_vp].running.load(std::memory_order_relaxed))) return;
    unsigned awake = 0;
    for (unsigned v = 0; v < max_vps; ++v) awake += v != tl_vp && (vps >> v & 1) && holds_older(v, generation);
    if (!awake) {
        ++state.remote_invalidations_alone;
        return;
    }
    if (flush_inside(generation, vps)) return;
    edit made{generation, vps};
    if (resident()) run_on_host(&host_remote_invalidate, &made);
    else host_remote_invalidate(&made);
}

// A VP's sleep: on its event until a wake or its deadline (the counter's, 0 none), on the host (a service from the VM).
namespace {
int host_vp_sleep(void *) {
    vp_slot &s = own_slot();
    if (!s.event) s.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    s.sleeping.store(true, std::memory_order_seq_cst);
    if (!s.woken.exchange(false, std::memory_order_seq_cst)) {
        DWORD ms = INFINITE;
        if (const uint64_t d = s.deadline.load(std::memory_order_acquire); d && dynamic.hz) {
            const uint64_t now = host_counter();
            ms = now >= d ? 0 : static_cast<DWORD>(std::min<uint64_t>((d - now) * 1000 / dynamic.hz, 1000));
        }
        if (ms) WaitForSingleObject(s.event, ms);
        s.woken.exchange(false, std::memory_order_seq_cst); // (as resident_woke's)
    }
    s.sleeping.store(false, std::memory_order_release);
    return 0;
}
int host_set_event(void *event) { return SetEvent(static_cast<HANDLE>(event)) ? 0 : -1; }
int host_cancel(void *vp) {
    WHvCancelRunVirtualProcessor(state.partition, static_cast<unsigned>(reinterpret_cast<uintptr_t>(vp)), 0);
    return 0;
}
}
void vp_sleep() {
    if (resident()) run_on_host(&host_vp_sleep, nullptr);
    else host_vp_sleep(nullptr);
}
void vp_wake(unsigned vp) {
    if (vp >= max_vps) return;
    vp_slot &s = vp_slots[vp];
    s.woken.store(true, std::memory_order_seq_cst);
    if (s.sleeping.load(std::memory_order_seq_cst) && s.event) {
        if (resident()) run_on_host(&host_set_event, s.event);
        else SetEvent(s.event);
    }
}
bool vp_kick(unsigned vp) {
    if (vp >= max_vps || !vp_slots[vp].created && vp) return false;
    // One not taken yet stands for this one too: its signal is on the way, or its target outside the VM takes it at its
    // next entry, and whichever takes it looks at everything rung before (an IPI to both threads of a core: one kick).
    if (vp_slots[vp].kick_pending.exchange(true, std::memory_order_acq_rel) && resident()) {
        ++apic.stats.kicks_joined;
        return true;
    }
    // Inside the VM: the wake vector through this VP's local APIC to the target's (an intercept, no exit); its interrupt
    // takes the kick (resident_wake_interrupt). A target outside the VM takes it at its next entry (the run loop looks
    // at kick_pending first; the interrupt then finds it taken).
    static const bool host_kicks = test_env("WHP_HOST_KICKS") != nullptr;
    if (resident() && !host_kicks && apic.kick_handler && apic.regs && my_apic().configured && vp_apics[vp].configured) {
        send_wake_vector(vp);
        return true;
    }
    if (resident()) ++apic.stats.kicks_by_host;
    void *const which = reinterpret_cast<void *>(static_cast<uintptr_t>(vp));
    if (resident()) run_on_host(&host_cancel, which);
    else host_cancel(which);
    return true;
}
void vp_set_deadline(uint64_t counter) { own_slot().deadline.store(counter, std::memory_order_release); }
void set_vp_kick_handler(void (*fn)(void *, uint64_t), void *opaque) {
    vp_kick_opaque = opaque;
    vp_kick_fn = fn;
}

void host_sleep(uint64_t ns) {
    if (!ns) return;
    // Counted below a millisecond alone: without MWAITX (Intel) that is a spin. An idle worker's nap of 1 ms (the Xbox's DSP
    // compilers, one thread each) is the timer's, or it takes a core whole.
    if (dynamic.hz && ns < 1'000'000) {
        // (By the host's own counter: the VM's offset from it is set while threads sleep here.)
        static volatile uint64_t never_written{};
        const uint64_t from = __rdtsc(), ticks = static_cast<uint64_t>(static_cast<unsigned __int128>(ns) * dynamic.hz / 1'000'000'000);
        for (uint64_t gone = 0; gone < ticks; gone = __rdtsc() - from) wait_for_change(&never_written, 0, ticks - gone);
        return;
    }
    static thread_local HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER due{};
    due.QuadPart = -static_cast<LONGLONG>(std::max<uint64_t>(1, ns / 100));
    if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, INFINITE);
    else Sleep(static_cast<DWORD>((ns + 999'999) / 1'000'000));
}
void host_wait_for_change(const volatile uint64_t *word, uint64_t seen, uint32_t us) {
    wait_for_change(word, seen, std::max<uint64_t>(1, dynamic.hz * us / 1'000'000));
}

extern "C" {
// The flush stub's list: the guard pages a stopped VP invalidates before it goes on (0: none).
uint64_t whp_guard_flush[whp::guard_pages] = {};
uint64_t whp_checkpoint_return = 0;
void whp_checkpoint_flush();
void whp_tlb_flush();
void whp_checkpoint_flush_end();
extern const uint32_t whp_c_mxcsr;
const uint32_t whp_c_mxcsr = 0x1F80;
bool whp_avx = true;
}

static bool vp_fsgsbase{};
bool fsgsbase() { return vp_fsgsbase; }

bool claim_low_va() {
    static bool claimed{};
    if (claimed) return true;
    constexpr uintptr_t low = 64ull << 30, shared_granule = 0x7ffe0000, above = 0x7fff0000;
    const auto shared = [](uintptr_t page) { return page == 0x7ffe0 || page == 0x7ffe8; };
    for (size_t i = 0; i != state.span_count; ++i)
        if (state.spans[i].address < low && !(state.spans[i].bytes == 4096 && shared(state.spans[i].address >> 12)))
            return false;
    // The shared pages' 64 KiB granule: nothing else can be placed in it.
    void *const below = VirtualAlloc(reinterpret_cast<void *>(0x10000), shared_granule - 0x10000,
                                     MEM_RESERVE, PAGE_NOACCESS);
    void *const rest = below ? VirtualAlloc(reinterpret_cast<void *>(above), low - above, MEM_RESERVE, PAGE_NOACCESS)
                             : nullptr;
    if (below && rest) return claimed = true;
    if (below) VirtualFree(below, 0, MEM_RELEASE);
    for (uintptr_t at = 0x10000; at < low;) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<void *>(at), &info, sizeof info)) return false;
        const uintptr_t base = reinterpret_cast<uintptr_t>(info.BaseAddress), end = base + info.RegionSize;
        if (info.State != MEM_FREE && !(info.RegionSize == 4096 && shared(base >> 12))) {
            if (console_diagnostics)
                std::fprintf(stderr, "[whp] host memory at %012llx-%012llx: no guest view at address 0\n",
                             (unsigned long long)base, (unsigned long long)end);
            return false;
        }
        at = end > at ? end : at + 0x10000;
    }
    return false;
}

bool resident() {
    uint16_t cs;
    asm volatile("mov %%cs, %0" : "=r"(cs));
    return (cs & 3) == 0;
}

namespace {
// The stopped VP's TSC register need not match what its RDTSC returns.
void calibrate_guest_counter() {
    if (dynamic.guest_calibrated || !resident()) return;
    int64_t best_offset = dynamic.offset;
    uint64_t best_span = ~uint64_t{0};
    for (int attempt = 0; attempt < 8; ++attempt) {
        wait_request request{0, 0, 1};
        const uint64_t before = __rdtsc();
        if (whp_host_call(dynamic_service, &request)) return;
        const uint64_t after = __rdtsc();
        if (after - before < best_span) {
            best_span = after - before;
            best_offset = static_cast<int64_t>(before / 2 + after / 2 - request.host);
        }
    }
    dynamic.calibration = {best_offset, dynamic.offset, best_span, true};
    dynamic.offset = best_offset;
    dynamic.guest_calibrated = true;
}
}

uint64_t timer_registers::get(unsigned n) const {
    if (context) return n < 16 ? context->gpr[n] : 0;
    WHV_REGISTER_NAME name = static_cast<WHV_REGISTER_NAME>(WHvX64RegisterRax + n);
    WHV_REGISTER_VALUE value{};
    if (n >= 16 || !ok(WHvGetVirtualProcessorRegisters(state.partition, this_vp(), &name, 1, &value),
                       "read stopped VP register")) return 0;
    return value.Reg64;
}

void timer_registers::set(unsigned n, uint64_t value) const {
    if (context) {
        if (n < 16) context->gpr[n] = value;
        return;
    }
    WHV_REGISTER_NAME name = static_cast<WHV_REGISTER_NAME>(WHvX64RegisterRax + n);
    WHV_REGISTER_VALUE v{};
    v.Reg64 = value;
    if (n < 16) ok(WHvSetVirtualProcessorRegisters(state.partition, this_vp(), &name, 1, &v),
                   "write stopped VP register");
}

bool timer_registers::protect_guard(unsigned index) const {
    if (index >= guard_pages || !guards[index].page || !guards[index].handler) return false;
    guard_state &g = guards[index];
    if (g.armed) { g.wanted = true; return true; }
    if (context) {
        if (__atomic_load_n(&tables_busy, __ATOMIC_RELAXED)) { ++apic.stats.refused_checkpoints; return false; }
        if (!state.tables.protect(g.page, 4096, true, false, true)) return false;
        g.armed = g.wanted = true;
        ++g.arms;
        return true;
    }
    // The VP stopped: it goes on through the flush stub, which invalidates the list's pages.
    WHV_REGISTER_NAME name = WHvX64RegisterRip;
    WHV_REGISTER_VALUE value{};
    if (!ok(WHvGetVirtualProcessorRegisters(state.partition, 0, &name, 1, &value), "read checkpoint RIP"))
        return false;
    const uint64_t stub = reinterpret_cast<uintptr_t>(&whp_checkpoint_flush);
    const uint64_t stub_end = reinterpret_cast<uintptr_t>(&whp_checkpoint_flush_end);
    // At the stub's entry: sent there at an earlier arm, not yet begun; its list takes this page.
    const bool queued = value.Reg64 == stub;
    // Inside it: it may have read the list already. The next stop arms this page.
    if (!queued && value.Reg64 - stub < stub_end - stub) { ++apic.stats.refused_checkpoints; return false; }
    const bool pending = state.tables.host_invalidation_pending();
    if (!state.tables.protect(g.page, 4096, true, false, false)) return false;
    if (!pending) state.tables.acknowledge_host_invalidation();
    g.armed = g.wanted = true;
    if (queued) {
        for (uint64_t &slot : whp_guard_flush)
            if (!slot) { slot = g.page; break; }
    } else {
        for (uint64_t &slot : whp_guard_flush) slot = 0;
        whp_guard_flush[0] = g.page;
        whp_checkpoint_return = value.Reg64;
        value.Reg64 = stub;
        if (!ok(WHvSetVirtualProcessorRegisters(state.partition, 0, &name, 1, &value), "enter checkpoint flush"))
            return false;
    }
    ++g.arms;
    return true;
}

bool timer_registers::protect_checkpoint() const { return protect_guard(0); }

bool set_timer_handler(timer_handler handler, void *opaque) {
    if (state.running || !state.vp) return false;
    dynamic.handler = handler;
    dynamic.opaque = opaque;
    if (!handler) return true;
    if (!dynamic.hz && !calibrate_counter()) return false;
    if (!state.services[dynamic_service].invoke &&
        !set_host_service(dynamic_service, {nullptr, sizeof(wait_request), &dynamic_wait_invoke}))
        return false;
    if (!dynamic.thread) {
        dynamic.stop = 0;
        dynamic.thread = CreateThread(nullptr, 64 * 1024, &dynamic_timer_thread, nullptr, 0, nullptr);
        if (!dynamic.thread) return false;
    }
    return true;
}

bool set_guard_page(unsigned vcpu, unsigned index, void *page, checkpoint_handler handler, void *opaque) {
    const auto address = reinterpret_cast<uintptr_t>(page);
    if (vcpu != 0 || index >= guard_pages || (address & 4095)) return false;
    for (unsigned i = 0; i != guard_pages; ++i)
        if (address && i != index && guards[i].page == address) return false;
    guard_state &g = guards[index];
    if (g.page && g.armed) {
        const tables_guard busy;
        if (!state.tables.protect(g.page, 4096, true, true, resident())) return false;
    }
    g.page = address;
    g.handler = handler;
    g.opaque = opaque;
    g.armed = g.wanted = false;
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
    if (g.armed || !find_span(g.page, 4096)) return true;
    const tables_guard busy;
    g.armed = true;
    ++g.arms;
    if (!state.tables.protect(g.page, 4096, true, false, resident())) {
        std::fprintf(stderr, "[whp] cannot write-protect guard page %u at %p\n", index,
                     reinterpret_cast<void *>(g.page));
        std::abort();
    }
    return true;
}

bool protect_checkpoint() { return protect_guard(0); }

void unprotect_guard(unsigned index) {
    if (index >= guard_pages) return;
    guard_state &g = guards[index];
    g.wanted = false;
    if (!g.armed) return;
    const tables_guard busy;
    g.armed = false;
    if (!state.tables.protect(g.page, 4096, true, true, resident())) std::abort();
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

uint64_t guest_counter() {
    if (!resident()) return host_to_guest(__rdtsc());
    if (!dynamic.guest_calibrated) calibrate_guest_counter();
    return __rdtsc();
}

uint64_t guest_counter_frequency() { return dynamic.hz; }
const volatile uint64_t *service_timer_target() { return &dynamic.target; }

void schedule_service_timer(uint64_t compare) {
    if (!dynamic.guest_calibrated) calibrate_guest_counter();
    dynamic.target = compare;
}

void unschedule_service_timer() { dynamic.target = 0; }

void wait_until(uint64_t counter) {
    if (!resident()) { host_wait_until(counter); return; }
    if (!dynamic.guest_calibrated) calibrate_guest_counter();
    wait_request request{counter, 0, 0};
    whp_host_call(dynamic_service, &request);
}

namespace {
void apic_configure() {
    apic_write(0xF0, 0x100 | apic_spurious_vector); // SVR: software-enabled
    apic_write(0x3E0, 0xB); // divide by 1
    apic_write(0x320, apic_timer_vector); // LVT timer: one-shot, unmasked
    my_apic().configured = true;
}

std::atomic<uint64_t> put_back{}; // exceptions that came with the flush stub's address (whp_resident_page_fault)
// Around a hlt, interrupts off: from the first to the second this VP uses no translation another VP's edit may change
// (its stacks and the runtime's own data keep theirs). The mark and the generation are read and written in opposite orders
// here and by the editor (remote_invalidate), so one of the two sees the other's.
inline void sleep_translations() {
    // WHP_STOP_SLEEPERS=1 (a test switch): an edit stops the sleeping VPs too, as before 2026-12-22.
    static const bool stopped = test_env("WHP_STOP_SLEEPERS") != nullptr;
    if (tl_vp != ~0u && !stopped) vp_slots[tl_vp].sleeps_at_hlt.store(true, std::memory_order_seq_cst);
}
inline void wake_translations() {
    if (tl_vp == ~0u) return;
    vp_slot &s = vp_slots[tl_vp];
    if (!s.sleeps_at_hlt.load(std::memory_order_relaxed)) return;
    s.sleeps_at_hlt.store(false, std::memory_order_seq_cst);
    flush_while_waiting(); // (where another VP's edit it must see came meanwhile)
}

// What an interrupt does first: the translations of a VP it wakes, and a flush put off at a hlt (the run loop's).
inline void flush_if_put_off() {
    wake_translations();
    if (tl_vp != ~0u && vp_slots[tl_vp].flush_on_wake.exchange(false, std::memory_order_acq_rel)) flush_this_tlb();
}

bool resident_timer_interrupt(fault_context &context) {
    flush_if_put_off();
    apic_write(0xB0, 0); // EOI
    ++apic.stats.interrupts;
    vp_apic_state &a = my_apic();
    const bool nap = a.nap_until && a.armed == a.nap_until;
    a.armed = 0;
    if (nap || !apic.handler) return true;
    // Early (armed for a deadline since put later) or no longer wanted: the wanted one armed, no further.
    if (!a.wanted) { ++apic.stats.unwanted_fires; return true; }
    if (__rdtsc() < a.wanted) {
        ++apic.stats.early_fires;
        program_service_timer(a.wanted);
        return true;
    }
    a.wanted = 0;
    a.nap_until = 0;
    const timer_registers registers{&context};
    const uint64_t next = apic.handler(apic.opaque, context.pc, __rdtsc(), registers);
    if (next) resident_schedule_service_timer(next);
    return true;
}

bool resident_wake_interrupt(fault_context &context) {
    flush_if_put_off();
    apic_write(0xB0, 0); // EOI
    ++apic.stats.wakes;
    // A kick sent this way (vp_kick): taken here, as the host's run loop would at the cancel's exit; inside this VP's
    // own edit of the tables it waits for the edit's end (after_tables_release, the host's way).
    if (apic.kick_handler && tl_vp != ~0u && vp_slots[tl_vp].kick_pending.load(std::memory_order_acquire)) {
        if (own_vm_side_holds_tables()) vp_slots[tl_vp].kick_deferred.store(true, std::memory_order_release);
        else if (vp_slots[tl_vp].kick_pending.exchange(false, std::memory_order_acq_rel)) {
            ++apic.stats.kicks_in_vm;
            const timer_registers registers{&context};
            (void)apic.kick_handler(apic.kick_opaque, context.pc, __rdtsc(), registers);
        }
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
}

bool set_resident_kick_handler(timer_handler handler, void *opaque) {
    if (state.running || !state.vp) return false;
    if (handler && !apic.regs) return false;
    apic.kick_handler = handler;
    apic.kick_opaque = opaque;
    return true;
}

bool set_resident_wake_handler(timer_handler handler, void *opaque) {
    if (state.running || !state.vp) return false;
    if (handler && !apic.regs) return false;
    apic.wake_handler = handler;
    apic.wake_opaque = opaque;
    return true;
}

std::atomic<bool> wakes_open{};
std::atomic<unsigned> wakes_under_way{};
void request_resident_wake() {
    wakes_under_way.fetch_add(1);
    struct done { ~done() { wakes_under_way.fetch_sub(1); } } leaving;
    // VP 0's local APIC accepts it once software-enabled (the caller is a host thread, with no APIC of its own).
    if (!wakes_open.load() || !state.partition || !apic.regs || !vp_apics[0].configured || !apic.wake_handler) return;
    WHV_INTERRUPT_CONTROL wake{};
    wake.Type = WHvX64InterruptTypeFixed;
    wake.DestinationMode = WHvX64InterruptDestinationModePhysical;
    wake.TriggerMode = WHvX64InterruptTriggerModeEdge;
    wake.Destination = 0; // VP 0's APIC ID
    wake.Vector = apic_wake_vector;
    __atomic_add_fetch(&apic.stats.wakes_requested, 1, __ATOMIC_RELAXED);
    WHvRequestInterrupt(state.partition, &wake, sizeof wake);
}

bool set_resident_timer_handler(timer_handler handler, void *opaque) {
    if (state.running || !state.vp) return false;
    if (handler && !apic.regs) {
        std::fprintf(stderr, "[whp-apic] no local APIC: the partition was created without one\n");
        return false;
    }
    apic.handler = handler;
    apic.opaque = opaque;
    for (auto &a : vp_apics) {
        a.configured = false;
        a.armed = 0;
        a.wanted = 0;
        a.nap_until = 0;
        a.woken.store(false);
        a.halted.store(false);
    }
    if (!handler) return true;
    if (!dynamic.hz && !calibrate_counter()) return false;
    apic.ticks_per_counter32 = static_cast<uint64_t>((static_cast<unsigned __int128>(apic.apic_hz) << 32) / dynamic.hz);
    if (!state.services[dynamic_service].invoke &&
        !set_host_service(dynamic_service, {nullptr, sizeof(wait_request), &dynamic_wait_invoke}))
        return false;
    if (console_diagnostics)
        std::fprintf(stderr, "[whp-apic] resident service timer: local APIC %.0f MHz, vector %02x, %s\n",
                     apic.apic_hz / 1e6, apic_timer_vector, apic.x2 ? "x2APIC" : "xAPIC");
    return true;
}

// The APIC's one-shot for `compare` (each write a hypervisor intercept).
namespace {
void program_service_timer(uint64_t compare) {
    const uint64_t now = __rdtsc();
    uint64_t ticks = compare > now ? static_cast<uint64_t>(
        (static_cast<unsigned __int128>(compare - now) * apic.ticks_per_counter32) >> 32) : 0;
    ticks = std::clamp<uint64_t>(ticks, 1, 0xffffffffu);
    my_apic().armed = compare;
    apic_write(0x380, static_cast<uint32_t>(ticks)); // initial count: (re)starts the one-shot
    ++apic.stats.arms;
}
}

void resident_schedule_service_timer(uint64_t compare) {
    if (!resident() || !apic.regs) return;
    if (!dynamic.guest_calibrated) calibrate_guest_counter();
    if (!my_apic().configured) apic_configure();
    // Each write is a hypervisor intercept.
    vp_apic_state &a = my_apic();
    uint64_t flags;
    asm volatile("pushfq; popq %0; cli" : "=r"(flags)::"memory");
    a.wanted = compare;
    if (a.armed && a.armed <= compare) {
        if (a.armed == compare) ++apic.stats.same_arms;
        else ++apic.stats.lazy_arms;
    } else {
        program_service_timer(compare);
    }
    if (flags & 0x200) asm volatile("sti" ::: "memory");
}

void resident_unschedule_service_timer() {
    if (!resident() || !apic.regs) return;
    my_apic().wanted = 0; // an interrupt still armed finds nothing wanted
}

// STI's one-instruction shadow makes the HLT the place an already pending interrupt is taken.
void resident_wait_until(uint64_t counter) {
    if (!resident()) { host_wait_until(counter); return; }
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

// Read with interrupts off: one arriving after the read is taken at the HLT, in STI's shadow.
void resident_halt_until_event(uint64_t counter, const volatile bool *woken) {
    if (!resident()) { host_wait_until(counter); return; }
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

// This VP's local APIC software-enabled (from inside, before it waits or is woken): a disabled one accepts no
// fixed interrupt, a wake's IPI included.
void prepare_resident_vp() {
    if (resident() && apic.regs && apic.handler && !my_apic().configured) apic_configure();
}
bool resident_timer_ready() { return apic.regs && apic.handler; }

// Until a wake (woken) or an interrupt (its timer's): HVF's WFI. A wake that came first ends it at once.
void resident_idle_until_woken() {
    vp_apic_state &a = my_apic();
    if (!a.configured) apic_configure();
    // WHP_IDLE_FALLBACK_US=n (a test switch): with no deadline armed, the VP's timer at n us, so a lost wake heals.
    static const uint64_t fallback_us = [] {
        const char *v = test_env("WHP_IDLE_FALLBACK_US");
        return v ? std::strtoull(v, nullptr, 10) : 0ull;
    }();
    if (fallback_us && !a.armed && dynamic.hz) resident_schedule_service_timer(__rdtsc() + dynamic.hz * fallback_us / 1'000'000);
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
// The caller looks for work after this. A locked exchange: with a plain store that look may pass it, and work and its wake coming
// between the two are lost, the look having seen none and the clear taking the wake (every VP asleep for good).
void resident_woke() { my_apic().woken.exchange(false, std::memory_order_seq_cst); }

// VP `vp`'s wake: sticky, and an IPI where it halts (from inside, the ICR: the hypervisor's, no exit here; from a
// host thread, an interrupt request).
void resident_wake_vp(unsigned vp) {
    if (vp >= max_vps) return;
    vp_apic_state &a = vp_apics[vp];
    a.woken.store(true, std::memory_order_seq_cst);
    if (!a.halted.load(std::memory_order_seq_cst) || !apic.regs) return;
    // WHP_HOST_WAKES=1 (a test switch): every wake an interrupt request from the host side, none through the ICR.
    static const bool host_wakes = test_env("WHP_HOST_WAKES") != nullptr;
    if (resident() && host_wakes) {
        run_on_host(+[](void *target) {
            WHV_INTERRUPT_CONTROL wake{};
            wake.Type = WHvX64InterruptTypeFixed;
            wake.DestinationMode = WHvX64InterruptDestinationModePhysical;
            wake.TriggerMode = WHvX64InterruptTriggerModeEdge;
            wake.Destination = static_cast<UINT32>(reinterpret_cast<uintptr_t>(target));
            wake.Vector = apic_wake_vector;
            return SUCCEEDED(WHvRequestInterrupt(state.partition, &wake, sizeof wake)) ? 0 : -1;
        }, reinterpret_cast<void *>(static_cast<uintptr_t>(vp)));
        return;
    }
    if (resident()) {
        send_wake_vector(vp);
        ++apic.stats.wakes_requested;
        return;
    }
    WHV_INTERRUPT_CONTROL wake{};
    wake.Type = WHvX64InterruptTypeFixed;
    wake.DestinationMode = WHvX64InterruptDestinationModePhysical;
    wake.TriggerMode = WHvX64InterruptTriggerModeEdge;
    wake.Destination = vp;
    wake.Vector = apic_wake_vector;
    WHvRequestInterrupt(state.partition, &wake, sizeof wake);
}

// On Intel a guest spinning on PAUSE becomes pause-loop exits.
bool resident_nap(uint64_t ticks) {
    if (!resident() || !apic.regs || !my_apic().configured) return false;
    uint64_t flags;
    asm volatile("pushfq; popq %0" : "=r"(flags)::"memory");
    if (!(flags & 0x200)) return false;
    asm volatile("cli" ::: "memory");
    const uint64_t prior = my_apic().armed, prior_wanted = my_apic().wanted, until = __rdtsc() + ticks;
    if (prior && prior <= until) {
        ++apic.stats.naps;
        sleep_translations();
        asm volatile("sti; hlt" ::: "memory"); // STI's shadow: a pending interrupt is taken at the HLT
        wake_translations();
        return true;
    }
    program_service_timer(until);
    my_apic().nap_until = until;
    ++apic.stats.naps;
    sleep_translations();
    asm volatile("sti; hlt" ::: "memory");
    asm volatile("cli" ::: "memory");
    wake_translations();
    const bool napping = my_apic().nap_until == until;
    my_apic().nap_until = 0;
    // What was wanted before, wanted again (an arm still pending for the nap fires early and arms for it).
    if (napping && prior_wanted && !my_apic().armed) program_service_timer(prior_wanted);
    asm volatile("sti" ::: "memory");
    return true;
}

resident_timer_stats get_resident_timer_stats() {
    auto stats = apic.stats;
    stats.checkpoint_arms = guards[0].arms;
    stats.checkpoint_hits = guards[0].hits;
    return stats;
}

// WinHvPlatform.dll is delay-loaded (it comes with the Windows Hypervisor Platform feature): without it no WHv call
// is made, as the first would end the process.
bool available() {
    static const bool loaded = LoadLibraryExW(L"WinHvPlatform.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32) != nullptr;
    if (!loaded) return false;
    BOOL present{};
    return SUCCEEDED(WHvGetCapability(WHvCapabilityCodeHypervisorPresent, &present, sizeof(present), nullptr)) && present;
}

// The parts of a range no span holds yet, each added as its own span: several threads register heaps whose regions
// grow between one thread's registration and the next.
bool add_memory_uncovered(void *pointer, size_t bytes, bool writable) {
    const std::lock_guard registering(registration_lock);
    const auto begin = reinterpret_cast<uintptr_t>(pointer), end = begin + bytes;
    std::array<std::pair<uintptr_t, uintptr_t>, 64> held{};
    size_t count = 0;
    for (size_t i = 0; i != state.span_count; ++i) {
        const auto &s = state.spans[i];
        if (s.address < end && begin < s.address + s.bytes) {
            if (count == held.size()) return false;
            held[count++] = {std::max(s.address, begin), std::min(s.address + s.bytes, end)};
        }
    }
    std::sort(held.begin(), held.begin() + count);
    uintptr_t at = begin;
    for (size_t i = 0; i <= count; ++i) {
        const uintptr_t gap_end = i < count ? held[i].first : end;
        if (gap_end > at && !add_memory(reinterpret_cast<void *>(at), gap_end - at, writable)) return false;
        if (i < count) at = std::max(at, held[i].second);
    }
    return true;
}

bool add_memory(void *pointer, size_t bytes, bool writable, bool executable) {
    const std::lock_guard registering(registration_lock);
    const auto address = reinterpret_cast<uintptr_t>(pointer);
    if (!state.partition || (state.running && !tl_register_while_running) || !range(address, bytes) ||
        state.span_count == state.spans.size())
        return false;
    if (const auto *s = find_span(address, bytes))
        return (!writable || s->writable) && (!executable || s->executable);
    for (size_t i = 0; i != state.span_count; ++i) {
        const auto &s = state.spans[i];
        if (address < s.address + s.bytes && s.address < address + bytes) return false;
    }
    const auto physical = backing_physical(address, bytes);
    if (physical + bytes > apic_physical) return false;
    auto flags = WHvMapGpaRangeFlagRead;
    if (writable) flags = WHV_MAP_GPA_RANGE_FLAGS(flags | WHvMapGpaRangeFlagWrite);
    if (executable) flags = WHV_MAP_GPA_RANGE_FLAGS(flags | WHvMapGpaRangeFlagExecute);
    if (!ok(WHvMapGpaRange(state.partition, pointer, physical, bytes, flags), "map stable backing")) return false;
    if (!state.tables.map(address, physical, bytes, writable, executable, false, state.large_backing)) {
        WHvUnmapGpaRange(state.partition, physical, bytes);
        return false;
    }
    state.spans[state.span_count] = {address, bytes, physical, writable, executable};
    std::atomic_thread_fence(std::memory_order_release); // the span whole before another thread counts it
    ++state.span_count;
    state.next_physical = physical + bytes;
    return true;
}

namespace {
constexpr unsigned fill_service = host_memory::service_id::fill;
struct fill_request { uint64_t address; };
int host_fill(void *, void *request) noexcept {
    const uintptr_t address = static_cast<fill_request *>(request)->address & ~uintptr_t{4095};
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(reinterpret_cast<void *>(address), &info, sizeof(info)) || info.State != MEM_COMMIT ||
        (info.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
        static std::atomic<unsigned> told{0};
        if (told.fetch_add(1) < 8)
            std::fprintf(stderr, "[whp] fill refused at %llx: region %llx + %llx, state %lx, protect %lx, type %lx\n",
                         static_cast<unsigned long long>(address), static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(info.BaseAddress)),
                         static_cast<unsigned long long>(info.RegionSize), info.State, info.Protect, info.Type);
        return -1;
    }
    uintptr_t begin = reinterpret_cast<uintptr_t>(info.BaseAddress), end = begin + info.RegionSize;
    // VirtualQuery merges like pages.
    for (size_t i = 0; i != state.span_count; ++i) {
        const auto &s = state.spans[i];
        const uintptr_t s_end = s.address + s.bytes;
        if (address >= s.address && address < s_end) {
            static std::atomic<unsigned> told{0};
            if (told.fetch_add(1) < 8) {
                uint64_t *leaf = state.tables.leaf_entry(address);
                std::fprintf(stderr, "[whp] fill refused at %llx: inside span %zu (%llx + %llx, physical %llx, %s); region %llx + %llx "
                                     "state %lx protect %lx type %lx; its PTE %llx\n",
                             static_cast<unsigned long long>(address), i, static_cast<unsigned long long>(s.address),
                             static_cast<unsigned long long>(s.bytes), static_cast<unsigned long long>(s.physical),
                             s.writable ? "writable" : "read-only", static_cast<unsigned long long>(begin),
                             static_cast<unsigned long long>(info.RegionSize), info.State, info.Protect, info.Type,
                             static_cast<unsigned long long>(leaf ? *leaf : ~0ull));
            }
            return -1;
        }
        if (s_end <= address && s_end > begin) begin = s_end;
        if (s.address > address && s.address < end) end = s.address;
    }
    // At most the 2 MB around the address (a region can be gigabytes: a mapped disc image's view); more on its next
    // fault.
    constexpr uintptr_t window = 2ull << 20;
    begin = std::max(begin, (address & ~(window - 1)));
    end = std::min(end, (address & ~(window - 1)) + window);
    const DWORD p = info.Protect & 0xff;
    const bool writable = p == PAGE_READWRITE || p == PAGE_WRITECOPY ||
                          p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY;
    const bool executable = p == PAGE_EXECUTE || p == PAGE_EXECUTE_READ ||
                            p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY;
    // (A registration while the VPs run: this service's own, made from a VP's host side.)
    tl_register_while_running = true;
    const bool added = add_memory(reinterpret_cast<void *>(begin), end - begin, writable, executable);
    tl_register_while_running = false;
    if (!added) {
        static std::atomic<unsigned> told{0};
        if (told.fetch_add(1) < 8)
            std::fprintf(stderr, "[whp] fill at %llx: mapping %llx + %llx refused (region %llx + %llx, type %lx, %zu spans)\n",
                         static_cast<unsigned long long>(address), static_cast<unsigned long long>(begin),
                         static_cast<unsigned long long>(end - begin),
                         static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(info.BaseAddress)),
                         static_cast<unsigned long long>(info.RegionSize), info.Type, state.span_count);
        return -1;
    }
    for (unsigned i = 0; i != guard_pages; ++i)
        if (guards[i].page && guards[i].wanted && !guards[i].armed && guards[i].page - begin < end - begin)
            protect_guard(i);
    ++state.fills;
    state.fill_bytes += end - begin;
    return 0;
}
}

bool fill_memory(uint64_t address) {
    fill_request request{address};
    return resident() && whp_host_call(fill_service, &request) == 0;
}

namespace {
constexpr size_t commit_chunk = 2ull << 20;
constexpr unsigned commit_service = host_memory::service_id::commit;
struct lazy_region {
    uintptr_t base{};
    size_t bytes{};
    DWORD protect{};
    std::array<std::atomic<uint64_t>, (16ull << 30) / commit_chunk / 64> committed{};
    std::atomic<size_t> used_chunks{};
    std::atomic<uint64_t> physical{};
    bool chunk_committed(size_t c) const {
        return (committed[c / 64].load(std::memory_order_acquire) >> (c % 64)) & 1;
    }
    void set_committed(size_t c) { committed[c / 64].fetch_or(uint64_t{1} << (c % 64), std::memory_order_release); }
    void clear_committed(size_t c) { committed[c / 64].fetch_and(~(uint64_t{1} << (c % 64)), std::memory_order_release); }
};
std::array<lazy_region, 4> lazy_regions{};
std::atomic<size_t> lazy_count{};
struct commit_request { uintptr_t address; size_t bytes; uint32_t error; };
lazy_region *lazy_region_of(uintptr_t address, size_t bytes) {
    for (size_t i = 0, n = lazy_count.load(std::memory_order_acquire); i != n; ++i) {
        auto &r = lazy_regions[i];
        if (address >= r.base && bytes <= r.bytes && address - r.base <= r.bytes - bytes) return &r;
    }
    return nullptr;
}

// The VP takes a nested page fault at each 4 KiB page it first touches; the hypervisor maps megabytes of them in
// one call in less time than a few of those faults.
void populate(uint64_t physical, size_t bytes) noexcept {
    using advise_t = HRESULT(WINAPI *)(WHV_PARTITION_HANDLE, const WHV_MEMORY_RANGE_ENTRY *, UINT32,
                                       WHV_ADVISE_GPA_RANGE_CODE, const void *, UINT32);
    static const auto advise = reinterpret_cast<advise_t>(reinterpret_cast<void *>(
        GetProcAddress(GetModuleHandleW(L"winhvplatform.dll"), "WHvAdviseGpaRange")));
    if (!advise) return;
    const WHV_MEMORY_RANGE_ENTRY entry{physical, bytes};
    WHV_ADVISE_GPA_RANGE_POPULATE advice{};
    advice.AccessType = WHvMemoryAccessWrite;
    advise(state.partition, &entry, 1, WHvAdviseGpaRangeCodePopulate, &advice, sizeof(advice));
}

// Commits and maps what comes after the last of each region the VP asked for.
struct memory_ahead {
    HANDLE thread{}, wake{};
    SRWLOCK lock = SRWLOCK_INIT;
    std::atomic<bool> quit{};
    static constexpr size_t data_chunks = (64ull << 20) / commit_chunk, code_chunks = (4ull << 20) / commit_chunk;

    void run() noexcept {
        while (WaitForSingleObject(wake, INFINITE) == WAIT_OBJECT_0 && !quit.load(std::memory_order_acquire))
            for (size_t i = 0, n = lazy_count.load(std::memory_order_acquire); i != n; ++i) prepare(lazy_regions[i]);
    }
    void prepare(lazy_region &r) noexcept {
        const uint64_t physical = r.physical.load(std::memory_order_acquire);
        const size_t used = r.used_chunks.load(std::memory_order_acquire), all = (r.bytes + commit_chunk - 1) / commit_chunk;
        if (!physical || !used) return;
        const size_t end = std::min(all, used + (r.protect == PAGE_EXECUTE_READWRITE ? code_chunks : data_chunks));
        for (size_t c = used; c < end && !quit.load(std::memory_order_acquire); ++c) {
            if (r.chunk_committed(c)) continue;
            const size_t at = c * commit_chunk, bytes = std::min(commit_chunk, r.bytes - at);
            if (!VirtualAlloc(reinterpret_cast<void *>(r.base + at), bytes, MEM_COMMIT, r.protect)) return;
            populate(physical + at, bytes);
            r.set_committed(c);
        }
    }
    // The VP and the host's threads that commit (render, DSP) ask from their own threads.
    struct held {
        SRWLOCK &lock;
        explicit held(SRWLOCK &l) : lock(l) { AcquireSRWLockExclusive(&lock); }
        ~held() { ReleaseSRWLockExclusive(&lock); }
    };
    void want(lazy_region &r, size_t chunks) noexcept {
        held hold{lock};
        if (r.used_chunks.load(std::memory_order_relaxed) < chunks) r.used_chunks.store(chunks, std::memory_order_release);
        if (!r.physical.load(std::memory_order_relaxed)) {
            const auto *s = state.vp ? find_span(r.base, r.bytes) : nullptr;
            if (!s) return;
            r.physical.store(s->physical + r.base - s->address, std::memory_order_release);
        }
        if (!thread) {
            wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            quit.store(false, std::memory_order_release);
            thread = wake ? CreateThread(nullptr, 0, [](void *self) -> DWORD {
                static_cast<memory_ahead *>(self)->run();
                return 0;
            }, this, 0, nullptr) : nullptr;
        }
        if (thread) SetEvent(wake);
    }
    void stop() noexcept {
        held hold{lock};
        if (thread) {
            quit.store(true, std::memory_order_release);
            SetEvent(wake);
            WaitForSingleObject(thread, INFINITE);
            CloseHandle(thread);
        }
        if (wake) CloseHandle(wake);
        thread = wake = nullptr;
        for (auto &r : lazy_regions) {
            r.physical.store(0, std::memory_order_relaxed);
            r.used_chunks.store(0, std::memory_order_relaxed);
        }
    }
} ahead;

uint32_t commit_chunks(lazy_region &r, uintptr_t address, size_t bytes) noexcept {
    const size_t last = (address + bytes - 1 - r.base) / commit_chunk;
    for (size_t c = (address - r.base) / commit_chunk; c <= last;) {
        if (r.chunk_committed(c)) { ++c; continue; }
        size_t end = c + 1;
        while (end <= last && !r.chunk_committed(end)) ++end;
        const uintptr_t begin = r.base + c * commit_chunk;
        const size_t run = std::min((end - c) * commit_chunk, r.bytes - c * commit_chunk);
        if (!VirtualAlloc(reinterpret_cast<void *>(begin), run, MEM_COMMIT, r.protect)) {
            const DWORD error = GetLastError();
            std::fprintf(stderr, "[whp] cannot commit %zu bytes at %p (Windows error %lu%s)\n", run,
                         reinterpret_cast<void *>(begin), static_cast<unsigned long>(error),
                         error == ERROR_COMMITMENT_LIMIT ? ": the system's commit limit" : "");
            return error ? error : ERROR_NOT_ENOUGH_MEMORY;
        }
        if (const uint64_t physical = r.physical.load(std::memory_order_relaxed)) populate(physical + c * commit_chunk, run);
        for (; c != end; ++c) r.set_committed(c);
    }
    ahead.want(r, last + 1);
    return 0;
}

int host_commit(void *, void *request) noexcept {
    auto &q = *static_cast<commit_request *>(request);
    auto *r = lazy_region_of(q.address, q.bytes);
    q.error = r ? commit_chunks(*r, q.address, q.bytes) : ERROR_INVALID_ADDRESS;
    return 0;
}
}

bool add_lazy_region(void *address, size_t bytes, bool executable) {
    const std::lock_guard registering(registration_lock);
    const size_t n = lazy_count.load(std::memory_order_relaxed);
    if (!bytes || n == lazy_regions.size() || bytes > lazy_regions[0].committed.size() * 64 * commit_chunk)
        return false;
    auto &r = lazy_regions[n];
    r.base = reinterpret_cast<uintptr_t>(address);
    r.bytes = bytes;
    r.protect = executable ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE;
    lazy_count.store(n + 1, std::memory_order_release);
    return true;
}

uint32_t commit_memory(void *address, size_t bytes) {
    const auto a = reinterpret_cast<uintptr_t>(address);
    auto *r = bytes ? lazy_region_of(a, bytes) : nullptr;
    if (!r) return ERROR_INVALID_ADDRESS;
    const size_t last = (a + bytes - 1 - r->base) / commit_chunk;
    size_t c = (a - r->base) / commit_chunk;
    while (c <= last && r->chunk_committed(c)) ++c;
    if (c > last && last < r->used_chunks.load(std::memory_order_relaxed)) return 0;
    if (!resident()) return commit_chunks(*r, a, bytes);
    commit_request request{a, bytes, ERROR_NOT_ENOUGH_MEMORY};
    return whp_host_call(commit_service, &request) == 0 ? request.error : ERROR_NOT_ENOUGH_MEMORY;
}

size_t release_memory(void *address, size_t bytes) {
    const auto a = reinterpret_cast<uintptr_t>(address);
    auto *r = bytes && !state.partition ? lazy_region_of(a, bytes) : nullptr;
    if (!r) return 0;
    size_t released = 0;
    for (size_t c = (a - r->base + commit_chunk - 1) / commit_chunk, end = (a + bytes - r->base) / commit_chunk; c < end; ++c) {
        if (!r->chunk_committed(c) || (c + 1) * commit_chunk > r->bytes) continue;
        if (!VirtualFree(reinterpret_cast<void *>(r->base + c * commit_chunk), commit_chunk, MEM_DECOMMIT)) continue;
        r->clear_committed(c);
        released += commit_chunk;
    }
    return released;
}

extern "C" uint32_t whp_commit_memory(void *address, size_t bytes) { return commit_memory(address, bytes); }
extern "C" size_t whp_release_memory(void *address, size_t bytes) { return release_memory(address, bytes); }
namespace {
constexpr unsigned host_commit_service = host_memory::service_id::host_commit;
uint32_t commit_host(uintptr_t address, size_t bytes) noexcept {
    if (VirtualAlloc(reinterpret_cast<void *>(address), bytes, MEM_COMMIT, PAGE_READWRITE)) return 0;
    const DWORD error = GetLastError();
    return error ? error : ERROR_NOT_ENOUGH_MEMORY;
}

int host_commit_mapped(void *, void *request) noexcept {
    auto &q = *static_cast<commit_request *>(request);
    q.error = commit_host(q.address, q.bytes);
    for (uintptr_t at = q.address & ~uintptr_t{4095}; !q.error && at < q.address + q.bytes;) {
        if (const auto *s = find_span(at, 1)) {
            at = s->address + s->bytes;
            continue;
        }
        fill_request fill{at};
        if (host_fill(nullptr, &fill)) q.error = ERROR_NOT_ENOUGH_MEMORY;
    }
    return 0;
}

bool mapped(uintptr_t address, size_t bytes) {
    for (uintptr_t at = address & ~uintptr_t{4095}; at < address + bytes;) {
        const auto *s = find_span(at, 1);
        if (!s) return false;
        at = s->address + s->bytes;
    }
    return true;
}
}

uint32_t commit_host_memory(void *address, size_t bytes) {
    const auto a = reinterpret_cast<uintptr_t>(address);
    if (!bytes) return ERROR_INVALID_PARAMETER;
    if (!resident()) return commit_host(a, bytes);
    if (mapped(a, bytes)) return 0;
    commit_request request{a, bytes, ERROR_NOT_ENOUGH_MEMORY};
    return whp_host_call(host_commit_service, &request) == 0 ? request.error : ERROR_NOT_ENOUGH_MEMORY;
}

extern "C" uint32_t whp_commit_host_memory(void *address, size_t bytes) { return commit_host_memory(address, bytes); }

namespace {
constexpr unsigned host_function_service = host_memory::service_id::host_function;
struct host_function_request {
    int (*fn)(void *);
    void *context;
    int result;
};
int host_function(void *, void *request) noexcept {
    auto &q = *static_cast<host_function_request *>(request);
    q.result = q.fn(q.context);
    return 0;
}
}

namespace {
struct host_function_count {
    std::atomic<int (*)(void *)> fn{};
    std::atomic<uint64_t> calls{};
};
host_function_count host_function_counts[32];
}
void report_host_functions() {
    const auto *base = reinterpret_cast<const unsigned char *>(GetModuleHandleW(nullptr));
    std::fprintf(stderr, "[whp] host functions from the VM:");
    for (const auto &c : host_function_counts) {
        int (*const fn)(void *) = c.fn.load();
        if (!fn) break;
        const char *name = fn == &host_nothing ? "deferred kick" : fn == &host_remote_invalidate ? "remote invalidation"
                         : fn == &host_vp_sleep ? "VP sleep" : fn == &host_set_event ? "VP wake (event)" : fn == &host_cancel ? "VP kick" : nullptr;
        if (name) std::fprintf(stderr, " %s %llu;", name, static_cast<unsigned long long>(c.calls.load()));
        else std::fprintf(stderr, " exe+%llx %llu;", static_cast<unsigned long long>(reinterpret_cast<const unsigned char *>(fn) - base),
                          static_cast<unsigned long long>(c.calls.load()));
    }
    std::fprintf(stderr, "\n");
}
int run_on_host(int (*fn)(void *), void *context) {
    if (!resident()) return fn(context);
    for (auto &c : host_function_counts) {
        int (*seen)(void *) = c.fn.load(std::memory_order_acquire);
        if (!seen && c.fn.compare_exchange_strong(seen, fn, std::memory_order_acq_rel)) seen = fn;
        if (seen == fn) { c.calls.fetch_add(1, std::memory_order_relaxed); break; }
    }
    host_function_request request{fn, context, -1};
    return whp_host_call(host_function_service, &request) == 0 ? request.result : -1;
}
bool add_module(const void *symbol) {
    const std::lock_guard registering(registration_lock);
    if (state.running) return false;
    HMODULE module{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(symbol), &module)) return false;
    const auto *base = reinterpret_cast<const unsigned char *>(module);
    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return false;
    const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
    const auto end = reinterpret_cast<uintptr_t>(base) + nt->OptionalHeader.SizeOfImage;
    auto current = reinterpret_cast<uintptr_t>(base);
    while (current < end) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<void *>(current), &info, sizeof(info)) || !info.RegionSize) return false;
        const auto next = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
        if (next <= current || next > end) return false;
        const DWORD p = info.Protect & 0xff;
        if (info.State == MEM_COMMIT && !(info.Protect & PAGE_GUARD) && p != PAGE_NOACCESS) {
            const bool writable = p == PAGE_READWRITE || p == PAGE_WRITECOPY ||
                                  p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY;
            const bool executable = p == PAGE_EXECUTE || p == PAGE_EXECUTE_READ ||
                                    p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY;
            if (!add_memory(reinterpret_cast<void *>(current), next - current, writable, executable)) return false;
        }
        current = next;
    }
    return true;
}

bool add_object(void *pointer, size_t bytes, bool writable) {
    const std::lock_guard registering(registration_lock);
    const auto address = reinterpret_cast<uintptr_t>(pointer);
    if (!bytes || address >= (1ull << 47) || bytes > (1ull << 47) - address) return false;
    const auto end = (address + bytes + 4095) & ~uintptr_t{4095};
    for (auto page = address & ~uintptr_t{4095}; page < end; page += 4096) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<void *>(page), &info, sizeof(info)) ||
            info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
        if (!add_memory(reinterpret_cast<void *>(page), 4096, writable)) return false;
    }
    return true;
}

bool attach_current_thread() {
    if (tl_thread_attached) return true;
    const std::lock_guard registering(registration_lock);
    if (!state.initialized || vps_running.load(std::memory_order_acquire)) return false;
    const DWORD tid = GetCurrentThreadId();
    if (!capture_environment() || !attach_crt_thread()) return false;
    const auto teb = reinterpret_cast<uintptr_t>(NtCurrentTeb());
    if (!add_object(reinterpret_cast<void *>(teb), 0x2000)) return false;
    const auto stack_base = *reinterpret_cast<uintptr_t *>(teb + 8);
    const auto stack_limit = *reinterpret_cast<uintptr_t *>(teb + 16);
    if (stack_limit >= stack_base || !add_memory(reinterpret_cast<void *>(stack_limit), stack_base - stack_limit, true)) return false;
    uintptr_t tls_vector{};
    std::memcpy(&tls_vector, reinterpret_cast<void *>(teb + 0x58), sizeof(tls_vector));
    HMODULE module{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
        reinterpret_cast<LPCWSTR>(&initialize), &module)) return false;
    const auto *base = reinterpret_cast<const unsigned char *>(module);
    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
    const auto dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
    if (dir.VirtualAddress) {
        const auto *tls = reinterpret_cast<const IMAGE_TLS_DIRECTORY64 *>(base + dir.VirtualAddress);
        const auto index = *reinterpret_cast<const DWORD *>(tls->AddressOfIndex);
        if (!tls_vector || index >= 4096 || !add_object(reinterpret_cast<void *>(tls_vector + index * 8), 8)) return false;
        const auto block = *reinterpret_cast<uintptr_t *>(tls_vector + index * 8);
        const auto size = tls->EndAddressOfRawData - tls->StartAddressOfRawData + tls->SizeOfZeroFill;
        if (!block || !size || !add_object(reinterpret_cast<void *>(block), size)) return false;
        image_tls_index = index;
        image_tls_bytes = size;
        tl_tls_vector = tls_vector;
        tl_tls_block = block;
    }
    if (!set_segment(WHvX64RegisterGs, teb, 0xffffffff, 16, 0xc093)) return false;
    if (!state.owner) state.owner = tid;
    state.thread_attached = true;
    tl_thread_attached = true;
    return true;
}

// The thread's TLS vector and block registered again where the loader moved them since (see tl_tls_vector).
bool refresh_thread_tls() {
    if (image_tls_index == ~size_t{0} || !tl_thread_attached) return true;
    const auto teb = reinterpret_cast<uintptr_t>(NtCurrentTeb());
    uintptr_t vector{};
    std::memcpy(&vector, reinterpret_cast<void *>(teb + 0x58), sizeof(vector));
    const uintptr_t block = vector ? *reinterpret_cast<uintptr_t *>(vector + image_tls_index * 8) : 0;
    if (vector == tl_tls_vector && block == tl_tls_block) return true;
    tl_register_while_running = true;
    const bool good = vector && block && add_object(reinterpret_cast<void *>(vector + image_tls_index * 8), 8) &&
                      add_object(reinterpret_cast<void *>(block), image_tls_bytes);
    tl_register_while_running = false;
    if (good) {
        tl_tls_vector = vector;
        tl_tls_block = block;
    } else {
        std::fprintf(stderr, "[whp] this thread's TLS moved (to %p) and could not be registered with the VM\n",
                     reinterpret_cast<void *>(vector));
    }
    return good;
}

// The allocator's memory registered from a host thread while VPs run (a thread the machine runs outside the VM):
// new spans only, which a running VP never held.
bool register_allocations_while_running() {
    tl_register_while_running = true;
    const bool good = heap_memory::register_allocations();
    tl_register_while_running = false;
    return good;
}

bool setup_vp_registers(unsigned vp);
uint64_t vp_xcr0{};
// This thread's VP: the first thread's VP 0 (made with the partition); a later thread's made here, with stacks and
// a TSS of its own and the first VP's registers. Only while no VP runs (memory is registered).
bool bind_this_thread(bool prepared) {
    if (tl_vp != ~0u) return true;
    const std::lock_guard registering(registration_lock);
    if (!state.initialized) return false;
    // VP 0 for the thread that enters first without being prepared (the machine's own, as on HVF, where it enters
    // first): the layer and the machine number their per-vCPU state from it.
    const unsigned vp = !prepared && !vp0_taken.exchange(true) ? 0 : vps_bound.fetch_add(1);
    if (vp >= max_vps) {
        std::fprintf(stderr, "[whp] more threads than the partition's %u VPs\n", max_vps);
        return false;
    }
    tl_vp = vp;
    vp_slot &slot = vp_slots[vp];
    if (!slot.event) slot.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!slot.event) return false;
    if (!vp) return true;
    static std::once_flag guard_stats_started;
    std::call_once(guard_stats_started, [] {
        if (!test_env("WHP_GUARD_STATS")) return;
        std::thread([] {
            for (;;) {
                Sleep(5000);
                if (!state.partition) return;
                std::fprintf(stderr, "[whp] guards:");
                for (unsigned v = 0; v < 9; ++v) {
                    const auto &c = vp_guard_stats[v];
                    std::fprintf(stderr, " VP%u f%llu s%llu a%llu(h%llu) d%llu", v, (unsigned long long)c.faults.load(),
                                 (unsigned long long)c.stale.load(), (unsigned long long)c.arms.load(),
                                 (unsigned long long)c.host_arms.load(), (unsigned long long)c.disarms.load());
                }
                std::fprintf(stderr, "\n");
            }
        }).detach();
    });
    static std::once_flag snapshot_started;
    std::call_once(snapshot_started, [] {
        const char *ms = test_env("WHP_SNAPSHOT_MS");
        if (!ms) return;
        const DWORD period = static_cast<DWORD>(std::strtoul(ms, nullptr, 10));
        std::thread([period] {
            for (;;) {
                Sleep(period);
                if (!state.partition) return;
                // Each 100 ms what every VP did, since the start: its time running, the hypervisor's part, nested page faults, host services.
                static ULONGLONG counted = 0;
                if (const ULONGLONG tick = GetTickCount64(); tick - counted >= 100) {
                    counted = tick;
                    char stamp[16];
                    wall_stamp(stamp);
                    for (unsigned v = 0; v < 9; ++v) {
                        WHV_PROCESSOR_RUNTIME_COUNTERS r{};
                        WHV_PROCESSOR_ACTIVITY_COUNTERS a{};
                        if (FAILED(WHvGetVirtualProcessorCounters(state.partition, v, WHvProcessorCounterSetRuntime, &r, sizeof r, nullptr)) ||
                            FAILED(WHvGetVirtualProcessorCounters(state.partition, v, WHvProcessorCounterSetIntercepts, &a, sizeof a, nullptr))) continue;
                        std::fprintf(stderr, "[whp] %s counters VP %u run %llu hv %llu npf %llu %llu io %llu %llu msr %llu %llu hlt %llu %llu svc %llu %llu\n", stamp, v,
                                     r.TotalRuntime100ns / 10, r.HypervisorRuntime100ns / 10, a.NestedPageFaultIntercepts.Count, a.NestedPageFaultIntercepts.Time100ns / 10,
                                     a.IoInstructions.Count, a.IoInstructions.Time100ns / 10, a.MsrAccesses.Count, a.MsrAccesses.Time100ns / 10,
                                     a.HaltInstructions.Count, a.HaltInstructions.Time100ns / 10,
                                     static_cast<unsigned long long>(state.service_calls[v].load()),
                                     static_cast<unsigned long long>(1000000.0 * static_cast<double>(state.service_ticks[v].load()) / static_cast<double>(dynamic.hz ? dynamic.hz : 1)));
                    }
                }
                std::fprintf(stderr, "[whp] VPs:");
                for (unsigned v = 0; v < 9; ++v)
                    std::fprintf(stderr, " %u:%s%s%s%s@%u", v, vp_slots[v].running.load() ? "run" : "out",
                                 vp_apics[v].halted.load() ? ",halted" : "", vp_slots[v].kick_pending.load() ? ",kick" : "",
                                 vp_slots[v].in_service.load() ? ",svc" : "", vp_slots[v].host_at.load());
                std::fprintf(stderr, " lock %llx\n", static_cast<unsigned long long>(state.tables.lock_owner()));
                {
                    const uint64_t now = host_counter();
                    std::fprintf(stderr, "[whp]   timers (us from now):");
                    for (unsigned v = 0; v < 9; ++v) {
                        const uint64_t armed = vp_apics[v].armed;
                        if (!armed) std::fprintf(stderr, " %u:none", v);
                        else std::fprintf(stderr, " %u:%lld%s", v,
                                          static_cast<long long>((static_cast<int64_t>(armed - now)) * 1000000 / static_cast<int64_t>(dynamic.hz ? dynamic.hz : 1)),
                                          vp_apics[v].woken.load() ? "(woken)" : "");
                    }
                    std::fprintf(stderr, "\n");
                }
                // Each halted VP's local APIC: TPR, SVR, the in-service and requested vectors at F0-FF, the timer's
                // LVT and count.
                for (unsigned v = 0; v < 9; ++v) {
                    if (!vp_apics[v].halted.load() || !vp_slots[v].created && v) continue;
                    alignas(16) static uint8_t page[4096];
                    UINT32 written = 0;
                    if (FAILED(WHvGetVirtualProcessorInterruptControllerState2(state.partition, v, page, sizeof page, &written))) continue;
                    const auto r = [&](unsigned off) { uint32_t x; std::memcpy(&x, page + off, 4); return x; };
                    std::fprintf(stderr, "[whp]   VP %u APIC: tpr %x svr %x isr7 %08x irr7 %08x lvt-timer %x count %x/%x\n", v, r(0x80), r(0xF0),
                                 r(0x170), r(0x270), r(0x320), r(0x390), r(0x380));
                }
                for (unsigned v = 0; v < max_vps; ++v)
                    if (vp_slots[v].in_service.load())
                        std::fprintf(stderr, "[whp]   VP %u in service %llu (word %llx)\n", v,
                                     static_cast<unsigned long long>(vp_slots[v].in_service.load() - 1),
                                     static_cast<unsigned long long>(vp_slots[v].service_word.load()));
                // WHP_SNAPSHOT_VPS=mask: those VPs alone (a stop costs the rest of the machine time too).
                static const unsigned wanted = test_env("WHP_SNAPSHOT_VPS") ? static_cast<unsigned>(std::strtoul(test_env("WHP_SNAPSHOT_VPS"), nullptr, 0)) : ~0u;
                for (unsigned v = 0; v < max_vps; ++v)
                    if ((wanted >> v & 1) && vp_slots[v].running.load()) {
                        vp_slots[v].snapshot_pending.store(true);
                        WHvCancelRunVirtualProcessor(state.partition, v, 0);
                    }
            }
        }).detach();
    });
    if (slot.created) return true;
    if (vps_running.load(std::memory_order_acquire)) {
        std::fprintf(stderr, "[whp] VP %u bound while a VP runs: prepare its thread first\n", vp);
        return false;
    }
    slot.stacks = static_cast<unsigned char *>(VirtualAlloc(nullptr, vp_stacks_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!slot.stacks || !add_memory(slot.stacks, vp_stacks_bytes, true)) return false;
    // Its TSS: IST1 (faults) and IST2 (interrupts) at the tops of the block's first and second 256 KB; the run
    // stack above them.
    const uint64_t ist1 = reinterpret_cast<uintptr_t>(slot.stacks + 0x40000), ist2 = reinterpret_cast<uintptr_t>(slot.stacks + 0x80000);
    std::memcpy(reinterpret_cast<void *>(tss_of(vp) + 36), &ist1, sizeof ist1);
    std::memcpy(reinterpret_cast<void *>(tss_of(vp) + 44), &ist2, sizeof ist2);
    if (!ok(WHvCreateVirtualProcessor(state.partition, vp, 0), "create VP") || !setup_vp_registers(vp)) return false;
    // Its local APIC at the first's address (each VP's own); not the bootstrap processor.
    if (apic.regs && !set_scalar(WHvX64RegisterApicBase, apic_physical | (apic.x2 ? 0xC00 : 0x800))) return false;
    // With the APIC emulated a VP past the first starts as an application processor does, waiting for a startup
    // IPI (it would not run, its first run canceled): made active.
    {
        WHV_REGISTER_NAME name = WHvRegisterInternalActivityState;
        WHV_REGISTER_VALUE value{};
        if (!ok(WHvSetVirtualProcessorRegisters(state.partition, vp, &name, 1, &value), "activate VP")) return false;
    }
    slot.created = true;
    return true;
}

bool prepare_vcpu_thread() { return bind_this_thread(true) && attach_current_thread(); }
unsigned current_vp() { return tl_vp; }

// A VP's registers as the first VP's are set: long mode, the partition's page tables, GDT and IDT, its own TSS.
// Called on the VP's own thread (this_vp() is it), or in initialize for VP 0.
bool setup_vp_registers(unsigned vp) {
    bool good = set_scalar(WHvX64RegisterCr0, 0x80010033) &&
                set_scalar(WHvX64RegisterCr3, state.tables.root_physical()) &&
                set_scalar(WHvX64RegisterCr4, vp_cr4) &&
                (!vp_xcr0 || set_scalar(WHvX64RegisterXCr0, vp_xcr0)) &&
                set_scalar(WHvX64RegisterEfer, 0xd00) &&
                set_segment(WHvX64RegisterCs, 0, 0xffffffff, 8, 0xa09b);
    for (auto name : {WHvX64RegisterDs, WHvX64RegisterEs, WHvX64RegisterSs, WHvX64RegisterFs, WHvX64RegisterGs})
        good = set_segment(name, 0, 0xffffffff, 16, 0xc093) && good;
    return good && set_segment(WHvX64RegisterTr, tss_of(vp), 103, static_cast<uint16_t>(24 + 16 * vp), 0x8b) &&
           set_table(WHvX64RegisterGdtr, reinterpret_cast<uintptr_t>(state.arena), static_cast<uint16_t>(24 + 16 * max_vps - 1)) &&
           set_table(WHvX64RegisterIdtr, reinterpret_cast<uintptr_t>(state.arena + 0x1000), 4095);
}

bool initialize() {
    if (state.initialized) return true;
    if (vm_generation) forget_vm();
    if (const char *value = test_env("WHP_LARGE_BACKING")) state.large_backing = std::strcmp(value, "0") != 0;
    if (console_diagnostics)
        std::fprintf(stderr, "[whp] large stable-backing leaves=%s; guest aliases remain 4 KiB\n",
                     state.large_backing ? "on" : "off");
    if (!install_stdio_service() || !install_time_service() || !install_lifetime_service() || !install_sync_service() || !install_allocation_redirects() || !install_exception_dispatch()) return false;
    HANDLE token{};
    TOKEN_ELEVATION elevation{}; DWORD got{};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    const bool token_ok = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &got) != 0;
    CloseHandle(token);
    if (!token_ok || elevation.TokenIsElevated) {
        std::fprintf(stderr, "[whp] requires an unelevated process; no elevation will be requested\n");
        return false;
    }
    if (!available()) return false;
    uint64_t supported_exceptions{};
    WHV_PROCESSOR_XSAVE_FEATURES host_xsave{};
    if (!ok(WHvGetCapability(WHvCapabilityCodeExceptionExitBitmap, &supported_exceptions,
                            sizeof(supported_exceptions), nullptr), "query exception intercepts") ||
        !ok(WHvGetCapability(WHvCapabilityCodeProcessorXsaveFeatures, &host_xsave, sizeof(host_xsave), nullptr),
            "query AVX state support")) return false;
    // Nothing here needs AVX2, nor AVX: the fault entries keep the YMM upper halves only where the CPU has them, and
    // the one AVX2 hash (source_check.cpp) asks the CPU first.
    whp_avx = host_xsave.XsaveSupport && host_xsave.AvxSupport;
    WHV_PROCESSOR_FEATURES_BANKS host_banks{};
    host_banks.BanksCount = WHV_PROCESSOR_FEATURES_BANKS_COUNT;
    const bool have_banks = SUCCEEDED(WHvGetCapability(WHvCapabilityCodeProcessorFeaturesBanks,
                                                      &host_banks, sizeof(host_banks), nullptr));
    const bool host_cet = have_banks && (host_banks.Bank1.CetSsSupport || host_banks.Bank1.CetIbtSupport);
    if (console_diagnostics)
        std::fprintf(stderr, "[whp] host xsave=%llx features=%llx/%llx\n", (unsigned long long)host_xsave.AsUINT64,
                     (unsigned long long)host_banks.AsUINT64[0], (unsigned long long)host_banks.AsUINT64[1]);
    // #PF, #GP, #DB and #DE, #MF/#XM and #NM
    const uint64_t exception_mask = supported_exceptions &
        ~((1ull << 19) | (1ull << 16) | (1ull << 14) | (1ull << 13) | (1ull << 7) | (1ull << 1) | 1ull);
    if (console_diagnostics) std::fprintf(stderr, "[whp] diagnostic exception mask=%llx\n", (unsigned long long)exception_mask);
    //   0: AVX2 state only, XSAVE, AVX, AVX2, FMA.
    //   1: as 0, with CET left out: CET state is supervisor state, which needs the XSAVES
    //      that 0 leaves out.
    //   2: AVX2 state plus the XSAVEOPT, XSAVEC and XSAVES forms.
    //   3: the host's own XSAVE features.
    unsigned attempt = 0;
    bool apic_emulated = false, set_up = false;
    // Each of the four first with x2APIC, then with xAPIC.
    for (; attempt < 8 && !set_up; ++attempt) {
        const unsigned way = attempt & 3;
        if (way == 1 && !host_cet) continue;
        WHV_PROCESSOR_XSAVE_FEATURES xsave = host_xsave;
        if (way <= 1) xsave.AsUINT64 &= 0x1d;
        else if (way == 2) xsave.AsUINT64 &= 0x1d | 0x1802;
        if (!ok(WHvCreatePartition(&state.partition), "create partition")) return false;
        WHV_EXTENDED_VM_EXITS exception_exits{};
        exception_exits.ExceptionExit = 1;
        bool good = ok(WHvSetPartitionProperty(state.partition, WHvPartitionPropertyCodeExtendedVmExits,
                                    &exception_exits, sizeof(exception_exits)), "enable fatal exception diagnostics") &&
            ok(WHvSetPartitionProperty(state.partition, WHvPartitionPropertyCodeExceptionExitBitmap,
                                    &exception_mask, sizeof(exception_mask)), "keep page, alignment, divide, debug and FP faults resident") &&
            ok(WHvSetPartitionProperty(state.partition, WHvPartitionPropertyCodeProcessorXsaveFeatures,
                                    &xsave, sizeof(xsave)), "set the XSAVE features");
        if (good && way == 1) {
            WHV_PROCESSOR_FEATURES_BANKS banks = host_banks;
            banks.Bank1.CetSsSupport = banks.Bank1.CetIbtSupport = 0;
            good = ok(WHvSetPartitionProperty(state.partition, WHvPartitionPropertyCodeProcessorFeaturesBanks,
                                              &banks, sizeof(banks)), "leave CET out");
        }
        // The local APIC: HLT then halts inside the hypervisor rather than exiting. x2APIC (apic_write) where the hypervisor
        // has it, else xAPIC. WHP_XAPIC=1 (a test switch): xAPIC, as before 2026-12-23.
        WHV_PARTITION_PROPERTY apic_mode{};
        apic_mode.LocalApicEmulationMode = WHvX64LocalApicEmulationModeX2Apic;
        apic.x2 = good && attempt < 4 && !test_env("WHP_XAPIC") && SUCCEEDED(WHvSetPartitionProperty(state.partition,
            WHvPartitionPropertyCodeLocalApicEmulationMode, &apic_mode, sizeof(apic_mode)));
        apic_mode.LocalApicEmulationMode = WHvX64LocalApicEmulationModeXApic;
        apic_emulated = apic.x2 || (good && ok(WHvSetPartitionProperty(state.partition,
            WHvPartitionPropertyCodeLocalApicEmulationMode, &apic_mode, sizeof(apic_mode)), "emulate the local APIC"));
        UINT32 count = max_vps; // VPs past the first are made as threads first enter
        good = good && ok(WHvSetPartitionProperty(state.partition, WHvPartitionPropertyCodeProcessorCount,
                                                  &count, sizeof(count)), "set CPU count");
        const HRESULT rc = good ? WHvSetupPartition(state.partition) : E_FAIL;
        set_up = good && SUCCEEDED(rc);
        const char *cet = way == 1 ? ", CET left out" : "";
        if (set_up) {
            if (attempt || console_diagnostics)
                std::fprintf(stderr, "[whp] partition setup %u taken (xsave=%llx%s)\n",
                             attempt, (unsigned long long)xsave.AsUINT64, cet);
        } else if (good)
            std::fprintf(stderr, "[whp] partition setup %u refused: HRESULT=%08lx (xsave=%llx%s)\n",
                         attempt, (unsigned long)rc, (unsigned long long)xsave.AsUINT64, cet);
        if (!set_up) { WHvDeletePartition(state.partition); state.partition = {}; }
    }
    if (!set_up) {
        std::fprintf(stderr, "[whp] the hypervisor refused every partition setup\n");
        shutdown();
        return false;
    }
    if (!ok(WHvCreateVirtualProcessor(state.partition, 0, 0), "create VP")) { shutdown(); return false; }
    state.vp = true;
    wakes_open = true;
    state.pool = static_cast<unsigned char *>(VirtualAlloc(nullptr, pool_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    state.arena = static_cast<unsigned char *>(VirtualAlloc(nullptr, arena_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!state.pool || !state.arena || !state.tables.initialize(state.pool, pool_bytes,
            backing_physical(reinterpret_cast<uintptr_t>(state.pool), pool_bytes)) ||
        !add_memory(state.pool, pool_bytes, true) || !add_memory(state.arena, arena_bytes, true) ||
        !add_module(reinterpret_cast<void *>(&initialize))) { shutdown(); return false; }
    state.tables.remote_invalidate = &remote_invalidate;
    // WHP_WINDOW_FLUSHES=0 (a test switch): an edit of a window flushes every VP.
    const char *const by_window = test_env("WHP_WINDOW_FLUSHES");
    if (!by_window || by_window[0] != '0') state.tables.users = &vps_using;
    state.tables.while_waiting = &flush_while_waiting;
    state.tables.after_release = &after_tables_release;

    auto put = [](size_t offset, uint64_t value) { std::memcpy(state.arena + offset, &value, sizeof(value)); };
    put(8, 0x00af9b000000ffffull); put(16, 0x00cf93000000ffffull);
    // A TSS per VP (each its own IST stacks), its descriptor at 24 + 16 * vp.
    for (unsigned vp = 0; vp < max_vps; ++vp) {
        const auto t = tss_of(vp);
        put(24 + 16 * vp, 103 | ((t & 0xffffff) << 16) | (0x89ull << 40) | ((t & 0xff000000) << 32));
        put(32 + 16 * vp, t >> 32);
    }
    put(0x2000 + 36, reinterpret_cast<uintptr_t>(state.arena + 0x40000));
    for (unsigned i = 0; i != 256; ++i) gate(i, reinterpret_cast<void *>(&whp_unhandled));
    const bool avx = whp_avx;
    gate(14, avx ? reinterpret_cast<void *>(&whp_page_fault) : reinterpret_cast<void *>(&whp_page_fault_sse));
    gate(0, avx ? reinterpret_cast<void *>(&whp_divide_error) : reinterpret_cast<void *>(&whp_divide_error_sse));
    gate(13, avx ? reinterpret_cast<void *>(&whp_general_protection) : reinterpret_cast<void *>(&whp_general_protection_sse));
    gate(1, avx ? reinterpret_cast<void *>(&whp_debug_trap) : reinterpret_cast<void *>(&whp_debug_trap_sse));
    gate(16, avx ? reinterpret_cast<void *>(&whp_x87_error) : reinterpret_cast<void *>(&whp_x87_error_sse));
    gate(19, avx ? reinterpret_cast<void *>(&whp_simd_error) : reinterpret_cast<void *>(&whp_simd_error_sse));
    gate(7, avx ? reinterpret_cast<void *>(&whp_device_not_available) : reinterpret_cast<void *>(&whp_device_not_available_sse));
    // IST2; spurious interrupts need no EOI.
    put(0x2000 + 44, reinterpret_cast<uintptr_t>(state.arena + 0x140000));
    gate(apic_timer_vector, avx ? reinterpret_cast<void *>(&whp_timer_interrupt) : reinterpret_cast<void *>(&whp_timer_interrupt_sse), 2);
    gate(apic_wake_vector, avx ? reinterpret_cast<void *>(&whp_wake_interrupt) : reinterpret_cast<void *>(&whp_wake_interrupt_sse), 2);
    gate(apic_flush_vector, reinterpret_cast<void *>(&whp_flush_interrupt), 2);
    gate(apic_spurious_vector, reinterpret_cast<void *>(&whp_spurious_interrupt), 2);
    // CR4: PAE, OSFXSR, OSXMMEXCPT, and OSXSAVE only where the CPU has XSAVE; XCR0 x87 and SSE, and AVX's state
    // where it has AVX. CR4.FSGSBASE where the CPU has it, CPUID.(7,0):EBX[0].
    const uint64_t cr4 = 0x620 | (host_xsave.XsaveSupport ? 0x40000 : 0);
    unsigned eax7{}, ebx7{}, ecx7{}, edx7{};
    vp_fsgsbase = __get_cpuid_count(7, 0, &eax7, &ebx7, &ecx7, &edx7) && (ebx7 & 1) &&
                  set_scalar(WHvX64RegisterCr4, cr4 | 0x10000);
    vp_cr4 = vp_fsgsbase ? cr4 | 0x10000 : cr4;
    vp_xcr0 = host_xsave.XsaveSupport ? (whp_avx ? 7 : 3) : 0;
    if (!setup_vp_registers(0)) { shutdown(); return false; }
    if (apic_emulated) {
        WHV_CAPABILITY clock{};
        void *page = VirtualAlloc(nullptr, 4096, MEM_RESERVE, PAGE_NOACCESS);
        const char *failed = !page                                                                          ? "no host VA"
            : !set_scalar(WHvX64RegisterApicBase, apic_physical | (apic.x2 ? 0xD00 : 0x900))                ? "APIC base rejected"
            : !state.tables.map(reinterpret_cast<uintptr_t>(page), apic_physical, 4096, true, false, false) ? "page not mapped"
            : FAILED(WHvGetCapability(WHvCapabilityCodeInterruptClockFrequency, &clock, sizeof(clock), nullptr)) ||
              !clock.InterruptClockFrequency ? "no APIC timer frequency" : nullptr;
        if (!failed) {
            apic.regs = static_cast<volatile uint32_t *>(page);
            whp_apic_page = apic.x2 ? nullptr : apic.regs;
            apic.apic_hz = clock.InterruptClockFrequency;
        } else std::fprintf(stderr, "[whp] the local APIC could not be placed (%s, GPA %llx); no resident service timer\n",
                            failed, static_cast<unsigned long long>(apic_physical));
    }
    if (!set_host_service(fill_service, {nullptr, sizeof(fill_request), &host_fill}) ||
        !set_host_service(commit_service, {nullptr, sizeof(commit_request), &host_commit}) ||
        !set_host_service(host_commit_service, {nullptr, sizeof(commit_request), &host_commit_mapped}) ||
        !set_host_service(host_function_service, {nullptr, sizeof(host_function_request), &host_function})) { shutdown(); return false; }
    ++vm_generation;
    state.initialized = true;
    if (console_diagnostics)
        std::fprintf(stderr, "[whp] initialized unelevated x64 resident runtime; %zu stable spans\n", state.span_count);
    return true;
}

bool set_fault_handler(void *opaque, fault_handler handler) {
    if (state.running) return false;
    state.fault_opaque = opaque; state.fault = handler;
    return true;
}

bool set_host_service(unsigned id, host_service_handler handler) {
    if (state.running || id >= state.services.size() || !handler.invoke || !handler.request_bytes ||
        handler.request_bytes > (1u << 20) || state.services[id].invoke) return false;
    state.services[id] = handler;
    return true;
}

int call_host_service(unsigned id, void *request) {
    if (resident()) return whp_host_call(id, request);
    // A host thread outside the VM (a command processor's) is on the host already: run here, as KVM's and HVF's do.
    if (id >= state.services.size() || !state.services[id].invoke) return -1;
    return state.services[id].invoke(state.services[id].opaque, request);
}

bool map_memory(uint64_t va, const void *backing, size_t bytes, bool writable) {
    const tables_guard busy;
    const auto address = reinterpret_cast<uintptr_t>(backing);
    const auto *s = find_span(address, bytes);
    if (!state.initialized || !s || (writable && !s->writable) ||
        !state.tables.map(va, s->physical + address - s->address, bytes, writable, false, resident())) return false;
    state.mappings += bytes / 4096;
    return true;
}

bool protect_memory(uint64_t va, size_t bytes, bool readable, bool writable) {
    const tables_guard busy;
    return state.initialized && state.tables.protect(va, bytes, readable, writable, resident());
}

bool unmap_memory(uint64_t va, size_t bytes) {
    const tables_guard busy;
    return state.initialized && state.tables.unmap(va, bytes, resident());
}

namespace {
// The host's shared pages: 0x7FFE0000, the user shared data, and 0x7FFE8000, the hypervisor's,
// which ntdll reads at fixed addresses.
struct shared_pages_state {
    struct page { uint64_t va{}, entry{}, *leaf{}; };
    struct site { uint64_t pc{}, caller{}, count{}; };
    bool out{}, found{};
    std::array<page, 2> pages{};
    unsigned page_count{}, mapped{};
    std::array<std::pair<uint64_t, uint64_t>, 128> modules{};
    unsigned module_count{};
    std::array<site, 256> sites{};
    uint64_t reads{}, lost{}, ticks{}, step_start{}, exe_begin{}, exe_end{};
} shared;
void forget_vm() {
    if (apic.regs) VirtualFree(const_cast<uint32_t *>(apic.regs), 0, MEM_RELEASE);
    apic = {};
    dynamic = {};
    for (guard_state &g : guards) g = {};
    shared.out = shared.found = false;
    shared.pages = {};
    shared.page_count = shared.mapped = shared.module_count = 0;
}

bool host_code(uint64_t pc) {
    for (unsigned i = 0; i != shared.module_count; ++i)
        if (pc - shared.modules[i].first < shared.modules[i].second) return true;
    return false;
}

uint64_t shared_read_caller(uint64_t sp) {
    uint64_t base{}, limit{};
    asm volatile("mov %%gs:8, %0\n\tmov %%gs:16, %1" : "=r"(base), "=r"(limit));
    const auto arena = reinterpret_cast<uint64_t>(state.arena);
    const uint64_t end = sp >= limit && sp < base ? base
                       : sp >= arena && sp < arena + arena_bytes ? arena + arena_bytes : sp;
    for (uint64_t at = sp; at + 8 <= end && at < sp + 64 * 8; at += 8) {
        const uint64_t value = *reinterpret_cast<const uint64_t *>(at);
        if (value >= shared.exe_begin && value < shared.exe_end) return value;
    }
    return 0;
}

void shared_read_record(uint64_t pc, uint64_t caller) {
    const size_t mask = shared.sites.size() - 1;
    size_t at = ((pc ^ (caller << 1)) * 0x9e3779b97f4a7c15ull) >> 56;
    for (size_t probe = 0; probe <= mask; ++probe, at = (at + 1) & mask) {
        auto &s = shared.sites[at];
        if (!s.count) { s.pc = pc; s.caller = caller; s.count = 1; return; }
        if (s.pc == pc && s.caller == caller) { ++s.count; return; }
    }
    ++shared.lost;
}

bool shared_page_event(fault_context &context) {
    if (context.error == fault_context::debug_trap) {
        uint64_t dr6;
        asm volatile("mov %%dr6, %0" : "=r"(dr6));
        if (!(dr6 & (1u << 14))) return false; // not a single step
        asm volatile("mov %0, %%dr6" ::"r"(dr6 & ~(uint64_t{1} << 14)));
        context.flags &= ~uint64_t{0x100};
        if (shared.mapped) {
            for (unsigned i = 0; i != shared.page_count; ++i)
                if (shared.mapped & (1u << i)) {
                    *shared.pages[i].leaf = 0;
                    asm volatile("invlpg (%0)" ::"r"(shared.pages[i].va) : "memory");
                }
            shared.mapped = 0;
            shared.ticks += __rdtsc() - shared.step_start;
        }
        return true;
    }
    // A not-present #PF
    if (context.error >= 0x10000 || (context.error & 1)) return false;
    for (unsigned i = 0; i != shared.page_count; ++i) {
        auto &p = shared.pages[i];
        if ((context.address & ~uint64_t{4095}) != p.va) continue;
        if (!host_code(context.pc)) return false;
        if (!shared.mapped) shared.step_start = __rdtsc();
        ++shared.reads;
        shared_read_record(context.pc, shared_read_caller(context.gpr[rsp]));
        *p.leaf = p.entry; // a not-present leaf is never cached: no INVLPG
        shared.mapped |= 1u << i;
        context.flags |= 0x100; // TF: a #DB after the one instruction
        return true;
    }
    return false;
}

std::string shared_read_where(uint64_t address) {
    char text[512];
    if (!address) return "-";
    HMODULE module{};
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(address), &module)) {
        std::snprintf(text, sizeof text, "%llx", (unsigned long long)address);
        return text;
    }
    char path[MAX_PATH]{};
    GetModuleFileNameA(module, path, sizeof path);
    const char *name = std::strrchr(path, '\\');
    name = name ? name + 1 : path;
    const auto *base = reinterpret_cast<const unsigned char *>(module);
    const auto rva = static_cast<uint32_t>(address - reinterpret_cast<uint64_t>(base));
    const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(
        base + reinterpret_cast<const IMAGE_DOS_HEADER *>(base)->e_lfanew);
    const auto dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    const char *best{};
    uint32_t best_rva{};
    if (dir.VirtualAddress) {
        const auto *e = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY *>(base + dir.VirtualAddress);
        const auto *functions = reinterpret_cast<const uint32_t *>(base + e->AddressOfFunctions);
        const auto *names = reinterpret_cast<const uint32_t *>(base + e->AddressOfNames);
        const auto *ordinals = reinterpret_cast<const uint16_t *>(base + e->AddressOfNameOrdinals);
        for (DWORD i = 0; i != e->NumberOfNames; ++i) {
            const uint32_t f = functions[ordinals[i]];
            if (f <= rva && f >= best_rva && (f < dir.VirtualAddress || f >= dir.VirtualAddress + dir.Size)) {
                best = reinterpret_cast<const char *>(base + names[i]);
                best_rva = f;
            }
        }
    }
    if (best) std::snprintf(text, sizeof text, "%s+%x (%s+%x)", name, rva, best, rva - best_rva);
    else std::snprintf(text, sizeof text, "%s+%x", name, rva);
    return text;
}

void shared_reads_report() {
    if (!shared.reads) return;
    const uint64_t tsc_hz = guest_counter_frequency();
    std::fprintf(stderr, "[whp] host code read the host's shared pages %llu times, outside the VM's view of them",
                 (unsigned long long)shared.reads);
    if (tsc_hz) std::fprintf(stderr, " (%.2f us each)", double(shared.ticks) / double(tsc_hz) * 1e6 / double(shared.reads));
    std::fprintf(stderr, "%s\n", shared.lost ? "; some not attributed" : "");
    std::vector<shared_pages_state::site> sites;
    for (const auto &s : shared.sites) if (s.count) sites.push_back(s);
    std::sort(sites.begin(), sites.end(), [](const auto &a, const auto &b) { return a.count > b.count; });
    for (size_t i = 0; i != sites.size() && i != 20; ++i)
        std::fprintf(stderr, "[whp]   %10llu  %s, caller %s\n", (unsigned long long)sites[i].count,
                     shared_read_where(sites[i].pc).c_str(), shared_read_where(sites[i].caller).c_str());
}

bool find_shared_pages() {
    shared.found = true;
    for (const uint64_t va : {uint64_t{0x7ffe0000}, uint64_t{0x7ffe8000}}) {
        if (!find_span(va, 4096)) {
            MEMORY_BASIC_INFORMATION info{};
            if (!VirtualQuery(reinterpret_cast<void *>(va), &info, sizeof info) || info.State != MEM_COMMIT ||
                (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) || !add_memory(reinterpret_cast<void *>(va), 4096, false))
                continue;
        }
        uint64_t *leaf = state.tables.leaf_entry(va);
        if (leaf && (*leaf & 1)) shared.pages[shared.page_count++] = {va, *leaf, leaf};
    }
    HMODULE modules[128];
    DWORD needed{};
    if (!EnumProcessModules(GetCurrentProcess(), modules, sizeof modules, &needed)) return false;
    for (DWORD i = 0; i != std::min<DWORD>(needed / sizeof(HMODULE), 128); ++i) {
        MODULEINFO info{};
        if (GetModuleInformation(GetCurrentProcess(), modules[i], &info, sizeof info))
            shared.modules[shared.module_count++] = {reinterpret_cast<uint64_t>(info.lpBaseOfDll), info.SizeOfImage};
        if (modules[i] == GetModuleHandleW(nullptr)) {
            shared.exe_begin = reinterpret_cast<uint64_t>(info.lpBaseOfDll);
            shared.exe_end = shared.exe_begin + info.SizeOfImage;
        }
    }
    static const bool reported = std::atexit(shared_reads_report) == 0;
    return shared.page_count != 0;
}
}

bool set_shared_pages_out(bool out) {
    if (!state.initialized || state.running) return false;
    if (out == shared.out) return true;
    if (out && !shared.found && !find_shared_pages()) return false;
    if (!shared.page_count) return !out;
    for (unsigned i = 0; i != shared.page_count; ++i) *shared.pages[i].leaf = out ? 0 : shared.pages[i].entry;
    shared.out = out;
    return true;
}

namespace {
bool deliver_fault(fault_context &context) {
    if (tl_fault.in_fault) return false;
    tl_fault.in_fault = true;
    for (size_t i = 0; i < context.gpr.size(); ++i) {
        volatile uint64_t &destination = tl_fault.last_fault.gpr[i];
        destination = context.gpr[i];
    }
    tl_fault.last_fault.pc = context.pc;
    tl_fault.last_fault.flags = context.flags;
    tl_fault.last_fault.error = context.error;
    tl_fault.last_fault.address = context.address;
    tl_fault.has_fault = true;
    tl_fault.last_fault_handled = state.fault && state.fault(state.fault_opaque, context);
    tl_fault.in_fault = false;
    return tl_fault.last_fault_handled;
}
}

// Each VP's guard pages (el1's set_guard_page): a write to an armed one calls its handler on that VP.
namespace {
struct vp_guard {
    uintptr_t page{};
    vp_guard_handler handler{};
    void *opaque{};
    bool armed{};
};
constexpr unsigned vp_guard_count = 32;
std::array<std::array<vp_guard, vp_guard_count>, max_vps> vp_guards{};
const WHV_REGISTER_NAME gpr_names[16]{WHvX64RegisterRax, WHvX64RegisterRcx, WHvX64RegisterRdx, WHvX64RegisterRbx,
                                      WHvX64RegisterRsp, WHvX64RegisterRbp, WHvX64RegisterRsi, WHvX64RegisterRdi,
                                      WHvX64RegisterR8,  WHvX64RegisterR9,  WHvX64RegisterR10, WHvX64RegisterR11,
                                      WHvX64RegisterR12, WHvX64RegisterR13, WHvX64RegisterR14, WHvX64RegisterR15};
}

bool set_vp_guard_page(unsigned vp, unsigned index, void *page, vp_guard_handler handler, void *opaque) {
    if (vp >= max_vps || index >= vp_guard_count || (reinterpret_cast<uintptr_t>(page) & 4095)) return false;
    vp_guard &g = vp_guards[vp][index];
    g.page = reinterpret_cast<uintptr_t>(page);
    g.handler = handler;
    g.opaque = opaque;
    g.armed = false;
    return true;
}

// The calling VP's guard: read-only in the tables, no other VP stopped (only its own thread touches it). Inside the
// VM the edit invalidates this VP's translation; from its host side (a kick's handler) the tables' generation moved,
// so the VP flushes its TLB as it enters again.
bool protect_vp_guard(unsigned index) {
    if (tl_vp == ~0u || index >= vp_guard_count) return false;
    vp_guard &g = vp_guards[tl_vp][index];
    if (!g.page) return false;
    if (g.armed) return true;
    if (!state.tables.protect(g.page, 4096, true, false, resident(), false)) return false;
    // From the host side the VP's TLB still holds the page writable: flushed as it enters again.
    if (!resident()) vp_slots[tl_vp].flush_requested.store(true, std::memory_order_release);
    g.armed = true;
    ++vp_guard_stats[tl_vp].arms;
    if (!resident()) ++vp_guard_stats[tl_vp].host_arms;
    return true;
}
void unprotect_vp_guard(unsigned index) {
    if (tl_vp == ~0u || index >= vp_guard_count) return;
    vp_guard &g = vp_guards[tl_vp][index];
    if (!g.page || !g.armed) return;
    state.tables.protect(g.page, 4096, true, true, resident(), false);
    g.armed = false;
    ++vp_guard_stats[tl_vp].disarms;
}

// A stopped VP's register (from its host side), by x86 encoding order.
uint64_t vp_register(unsigned vp, unsigned n) {
    WHV_REGISTER_VALUE v{};
    if (n < 16) WHvGetVirtualProcessorRegisters(state.partition, vp, &gpr_names[n], 1, &v);
    return v.Reg64;
}
void set_vp_register(unsigned vp, unsigned n, uint64_t value) {
    WHV_REGISTER_VALUE v{};
    v.Reg64 = value;
    if (n < 16) WHvSetVirtualProcessorRegisters(state.partition, vp, &gpr_names[n], 1, &v);
}

// A guard page's handler runs in C on IST1, where a fault's delivery begins at the top each time: one of the handler's own (another
// guard page, a translation older than the tables) went over the handler's frames and the context it was given. The top is this
// much lower while a handler runs (each stack holds 244 KB or more).
constexpr uint64_t handler_frames = 64ull << 10;
class lowered_ist1 {
    uint8_t *const slot;
    uint64_t top{};
    void put(uint64_t value) {
        std::memcpy(slot, &value, sizeof value);
        asm volatile("" ::: "memory");
    }

public:
    lowered_ist1() : slot(reinterpret_cast<uint8_t *>(tss_of(this_vp()) + 36)) {
        std::memcpy(&top, slot, sizeof top);
        put(top - handler_frames);
    }
    ~lowered_ist1() { put(top); }
    lowered_ist1(const lowered_ist1 &) = delete;
    lowered_ist1 &operator=(const lowered_ist1 &) = delete;
};

extern "C" bool whp_resident_page_fault(fault_context *context) {
    // The host sends a stopped VP through whp_tlb_flush by its RIP (the run loop). One stopped while an exception was still
    // being delivered (the first ones, their stack not mapped until then) takes it after that, with the stub's address for its
    // own: back to where it was, which the host pushed (the stub has not run), and flushed here. The handler had known nothing
    // of that address: a run in some forty ended so as the Xbox 360's threads first ran. (Not the push's own fault; and an
    // interrupt goes back to the stub.)
    if (context->pc == reinterpret_cast<uintptr_t>(&whp_tlb_flush) && context->error != fault_context::timer_interrupt &&
        context->error != fault_context::wake_interrupt && !(context->error < 0x10000 && context->address - (context->gpr[4] - 8) < 8)) {
        context->pc = *reinterpret_cast<const uint64_t *>(context->gpr[4]);
        context->gpr[4] += 8;
        flush_this_tlb();
        put_back.fetch_add(1, std::memory_order_relaxed);
    }
    // A write to one of this VP's guard pages: its handler (armed), else a stale translation, now gone (the fault
    // invalidated it): on.
    // (A #PF's error word only: an interrupt's or exception's is a sentinel near ~0, whose bit 1 may be set (the wake
    // interrupt's): taken here, it was never acknowledged, and its vector in service blocked every later one.)
    if (tl_vp != ~0u && context->error < 0x10000 && (context->error & 2))
        for (const vp_guard &g : vp_guards[tl_vp])
            if (g.handler && context->address - g.page < 4096) {
                if (!g.armed) return ++vp_guard_stats[tl_vp].stale, true;
                ++vp_guard_stats[tl_vp].faults;
                bool taken;
                {
                    const lowered_ist1 own;
                    taken = g.handler(g.opaque, context->address, *context);
                }
                if (taken) return true;
                std::fprintf(stderr, "[whp] VP %u: a write to its guard page %llx at %llx refused by its handler (pc %llx, r14 %llx)\n", tl_vp,
                             static_cast<unsigned long long>(g.page), static_cast<unsigned long long>(context->address),
                             static_cast<unsigned long long>(context->pc), static_cast<unsigned long long>(context->gpr[14]));
                return false;
            }
    // WHP_TRACE_FAULTS=1: a worker VP's first page faults (address, error code, pc).
    static const bool trace_faults = test_env("WHP_TRACE_FAULTS") != nullptr;
    if (trace_faults && tl_vp && tl_vp != ~0u) {
        static thread_local unsigned traced;
        if (traced < 20) {
            ++traced;
            std::fprintf(stderr, "[whp] VP %u fault %llx error %llx pc %llx\n", tl_vp, static_cast<unsigned long long>(context->address),
                         static_cast<unsigned long long>(context->error), static_cast<unsigned long long>(context->pc));
        }
    }
    if (context->error == fault_context::timer_interrupt) return resident_timer_interrupt(*context);
    if (context->error == fault_context::wake_interrupt) return resident_wake_interrupt(*context);
    if (shared.out && shared_page_event(*context)) return true;
    // A #PF write to an armed guard page.
    guard_state *hit = nullptr;
    if (context->error < 0x10000 && (context->error & 2))
        for (guard_state &g : guards)
            if (g.armed && g.handler && context->address - g.page < 4096) { hit = &g; break; }
    if (hit && !hit->wanted) {
        const tables_guard busy;
        hit->armed = false;
        ++hit->late_opens;
        return state.tables.protect(hit->page, 4096, true, true, true);
    }
    state.faults++;
    if (hit) {
        ++hit->hits;
        const lowered_ist1 own;
        return hit->handler(hit->opaque, context->address, *context);
    }
    return deliver_fault(*context);
}

void note_progress() { progress_marks = progress_marks + 1; }

namespace {
std::atomic<bool> guest_abandoned{};
char abandon_reason[384];
std::atomic<unsigned> runs_inside{}; // threads between the start of a run and its end
// Every VP's thread asked to end its run: its cancel, and its event where it sleeps outside the VM. Each looks at guest_abandoned
// before it enters again.
std::mutex asking; // no cancel meets the partition as it goes (shutdown)
void ask_all_out() {
    const std::lock_guard alone(asking);
    if (!state.initialized) return;
    for (unsigned v = 0; v != max_vps; ++v) {
        if (v && !vp_slots[v].created) continue;
        WHvCancelRunVirtualProcessor(state.partition, v, 0);
        vp_slots[v].woken.store(true, std::memory_order_seq_cst);
        if (vp_slots[v].event) SetEvent(vp_slots[v].event);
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
}

unsigned abandon(const char *reason, unsigned patience_ms) {
    const unsigned inside = runs_inside.load();
    const uint64_t began = GetTickCount64();
    note_abandoned(reason);
    // (Asked again until all are out: a cancel that meets a thread between two runs, or a wake before its sleep, can be lost.)
    while (runs_inside.load() && GetTickCount64() - began < patience_ms) {
        Sleep(1);
        ask_all_out();
    }
    const unsigned left = runs_inside.load();
    std::fprintf(stderr, "[whp] the guest left from outside (%s): %u of %u VPs out of the VM after %llu ms\n", reason, inside - std::min(inside, left), inside,
                 static_cast<unsigned long long>(GetTickCount64() - began));
    return left;
}

const char *abandoned_reason() {
    return guest_abandoned.load(std::memory_order_acquire) ? abandon_reason : nullptr;
}

int enter(int (*fn)(void *), void *arg) {
    if (!state.initialized || !fn) return -1;
    if (!bind_this_thread(false)) {
        std::fprintf(stderr, "[whp] this thread has no VP (bound %u of %u)\n", vps_bound.load(), max_vps);
        return -1;
    }
    const unsigned vp = this_vp();
    if (vp_slots[vp].running.load(std::memory_order_acquire)) {
        std::fprintf(stderr, "[whp] VP %u entered while it runs\n", vp);
        return -1;
    }
    if (!attach_current_thread()) {
        std::fprintf(stderr, "[whp] VP %u: its thread could not be attached (another VP running: %u)\n", vp, vps_running.load());
        return -1;
    }
    if (!refresh_thread_tls()) return -1;
    WHV_REGISTER_NAME names[] = {WHvX64RegisterRip, WHvX64RegisterRsp, WHvX64RegisterRflags, WHvX64RegisterRcx, WHvX64RegisterRdx};
    WHV_REGISTER_VALUE values[5]{};
    values[0].Reg64 = reinterpret_cast<uintptr_t>(&whp_guest_entry);
    values[1].Reg64 = run_stack_of(vp);
    values[2].Reg64 = apic.handler ? 0x202 : 2; // IF
    values[3].Reg64 = reinterpret_cast<uintptr_t>(fn);
    values[4].Reg64 = reinterpret_cast<uintptr_t>(arg);
    if (!ok(WHvSetVirtualProcessorRegisters(state.partition, vp, names, 5, values), "set payload entry")) return -1;
    static const bool trace_vps = test_env("WHP_TRACE_VPS") != nullptr;
    if (trace_vps) std::fprintf(stderr, "[whp] VP %u enters (rsp %llx)\n", vp, static_cast<unsigned long long>(values[1].Reg64));
    if (!vp)
        for (unsigned i = 0; i != guard_pages; ++i)
            if (guards[i].page && guards[i].wanted && !guards[i].armed) protect_guard(i);
    state.tables.acknowledge_host_invalidation();
    profile.configure();
    const bool sampling = profile.enabled(state.entries);
    struct deadline_guard {
        PTP_TIMER timer{};
        WHV_PARTITION_HANDLE partition{};
        unsigned vp{};
        volatile LONG expired{};
        uint64_t progress{};
        ~deadline_guard() {
            if (!timer) return;
            SetThreadpoolTimer(timer, nullptr, 0, 0);
            WaitForThreadpoolTimerCallbacks(timer, TRUE);
            CloseThreadpoolTimer(timer);
        }
    } deadline;
    deadline.partition = state.partition;
    deadline.vp = vp;
    deadline.timer = CreateThreadpoolTimer(
        [](PTP_CALLBACK_INSTANCE, void *opaque, PTP_TIMER) {
            auto &guard = *static_cast<deadline_guard *>(opaque);
            // Windows 9x spins in its idle loop instead of halting.
            if (const uint64_t marks = progress_marks; marks != guard.progress) {
                guard.progress = marks;
                return;
            }
            // A VP halted in its idle wait is not stuck (the 360's workers sleep there for minutes at a time).
            if (vp_apics[guard.vp].halted.load(std::memory_order_acquire)) return;
            InterlockedExchange(&guard.expired, 1);
            WHvCancelRunVirtualProcessor(guard.partition, guard.vp, 0);
        }, &deadline, nullptr);
    if (!deadline.timer) return -1;
    ULARGE_INTEGER due{};
    due.QuadPart = static_cast<uint64_t>(-60ll * 10000000);
    FILETIME due_time{due.LowPart, due.HighPart};
    deadline.progress = progress_marks;
    SetThreadpoolTimer(deadline.timer, &due_time, 60000, 0);
    uint64_t deadline_scheduled_at = GetTickCount64();
    deadline_guard sample_timer;
    if (sampling) {
        sample_timer.timer = CreateThreadpoolTimer(
            [](PTP_CALLBACK_INSTANCE, void *partition, PTP_TIMER) {
                WHvCancelRunVirtualProcessor(partition, 0, 0);
            }, state.partition, nullptr);
        if (!sample_timer.timer) return -1;
        ULARGE_INTEGER sample_due{};
        const int64_t first = 1 + static_cast<int64_t>(__rdtsc() % (profile.period * 10000ull));
        sample_due.QuadPart = static_cast<uint64_t>(-first);
        FILETIME sample_time{sample_due.LowPart, sample_due.HighPart};
        SetThreadpoolTimer(sample_timer.timer, &sample_time, profile.period, 0);
    }
    frame_measurement measurement;
    state.entries++;
    tl_fault.has_fault = false;
    // From here a failure leaves the guest mid-run, with whatever it held (el1::abandoned_reason).
    struct abandon_on_failure {
        bool returned{};
        ~abandon_on_failure() {
            if (!returned) note_abandoned("its run in the VM stopped where WHP cannot follow (the [whp] lines say where)");
            runs_inside.fetch_sub(1);
        }
    } running;
    runs_inside.fetch_add(1);
    for (;;) {
        if (guest_abandoned.load(std::memory_order_acquire)) return -1;
        WHV_RUN_VP_EXIT_CONTEXT out{};
        // A kick that came while this VP was outside its run (a host service): its cancel may have found nothing to stop.
        if (own_vm_side_holds_tables()) {
            if (vp_slots[vp].kick_pending.load(std::memory_order_acquire)) vp_slots[vp].kick_deferred.store(true, std::memory_order_release);
        } else if (vp_slots[vp].kick_pending.exchange(false, std::memory_order_acq_rel) && vp_kick_fn) {
            WHV_REGISTER_NAME rip_name = WHvX64RegisterRip;
            WHV_REGISTER_VALUE rip{};
            WHvGetVirtualProcessorRegisters(state.partition, vp, &rip_name, 1, &rip);
            vp_slots[vp].host_at.store(__LINE__);
            vp_kick_fn(vp_kick_opaque, rip.Reg64);
        }
        vp_slots[vp].host_at.store(__LINE__);
        if (!vp) state.running = true;
        vp_slots[vp].running.store(true, std::memory_order_seq_cst);
        vps_running.fetch_add(1, std::memory_order_seq_cst);
        // Another VP, or the host, changed a present entry since this VP last ran: its TLB flushed (a CR3 write).
        // Marked running first: an edit after this look sees it running and waits for the next (remote_invalidate).
        // One asleep at its hlt looks at the generation itself as it wakes (wake_translations).
        if (vp_slots[vp].sleeps_at_hlt.load(std::memory_order_acquire)) {
            if (vp_slots[vp].flush_requested.exchange(false, std::memory_order_acq_rel)) vp_slots[vp].flush_on_wake.store(true, std::memory_order_release);
        } else if (whp_flush_lines[vp].behind() || vp_slots[vp].flush_requested.exchange(false, std::memory_order_acq_rel)) {
            // Through the flush stub, inside: the VP's RIP pushed on its stack (its own memory, mapped).
            WHV_REGISTER_NAME names[]{WHvX64RegisterRip, WHvX64RegisterRsp};
            WHV_REGISTER_VALUE values[2]{};
            if (!ok(WHvGetVirtualProcessorRegisters(state.partition, vp, names, 2, values), "read VP for a TLB flush")) return -1;
            // At a hlt (sti's shadow: a redirect would let a pending interrupt in before it, and the hlt would then
            // sleep through it): flushed at its next interrupt instead, before anything else (resident_*_interrupt).
            const bool at_hlt = find_span(values[0].Reg64, 1) && *reinterpret_cast<const uint8_t *>(values[0].Reg64) == 0xF4;
            if (at_hlt) vp_slots[vp].flush_on_wake.store(true, std::memory_order_release);
            // (Already at the stub's entry, a halted VP redirected before: it flushes when it runs.)
            else if (values[0].Reg64 != reinterpret_cast<uintptr_t>(&whp_guest_entry) &&
                values[0].Reg64 != reinterpret_cast<uintptr_t>(&whp_tlb_flush)) {
                values[1].Reg64 -= 8;
                *reinterpret_cast<uint64_t *>(values[1].Reg64) = values[0].Reg64;
                values[0].Reg64 = reinterpret_cast<uintptr_t>(&whp_tlb_flush);
                if (!ok(WHvSetVirtualProcessorRegisters(state.partition, vp, names, 2, values), "redirect VP to a TLB flush"))
                    return -1;
            }
            whp_flush_lines[vp].seen.store(state.tables.generation(), std::memory_order_seq_cst); // (what is edited till here, the flush sees)
            ++state.entry_flushes;
        }
        vp_slots[vp].host_at.store(__LINE__);
        const HRESULT rc = WHvRunVirtualProcessor(state.partition, vp, &out, sizeof(out));
        vp_slots[vp].host_at.store(__LINE__);
        vps_running.fetch_sub(1, std::memory_order_acq_rel);
        vp_slots[vp].running.store(false, std::memory_order_release);
        if (!vp) state.running = false;
        if (!ok(rc, "run resident payload")) return -1;
        if (trace_vps && vp) std::fprintf(stderr, "[whp] VP %u exit %x at %llx\n", vp, unsigned(out.ExitReason), static_cast<unsigned long long>(out.VpContext.Rip));
        // WHP_SNAPSHOT_MS=n (a test switch): every n ms each VP's registers, the words at its RSP and CR2.
        if (out.ExitReason == WHvRunVpExitReasonCanceled && vp_slots[vp].snapshot_pending.exchange(false)) {
            const WHV_REGISTER_NAME names[]{WHvX64RegisterRip, WHvX64RegisterRsp, WHvX64RegisterRax, WHvX64RegisterRcx,
                                            WHvX64RegisterRdx, WHvX64RegisterCr2, WHvX64RegisterRflags};
            WHV_REGISTER_VALUE v[7]{};
            if (SUCCEEDED(WHvGetVirtualProcessorRegisters(state.partition, vp, names, 7, v))) {
                char stamp[16];
                wall_stamp(stamp);
                std::fprintf(stderr, "[whp] %s snapshot VP %u rip %llx rsp %llx rax %llx rcx %llx rdx %llx cr2 %llx fl %llx;", stamp, vp,
                             (unsigned long long)v[0].Reg64, (unsigned long long)v[1].Reg64, (unsigned long long)v[2].Reg64,
                             (unsigned long long)v[3].Reg64, (unsigned long long)v[4].Reg64, (unsigned long long)v[5].Reg64,
                             (unsigned long long)v[6].Reg64);
                const unsigned words = find_span(v[1].Reg64, 320) ? 40 : find_span(v[1].Reg64, 64) ? 8 : 0;
                if (words)
                    for (unsigned n = 0; n < words; ++n)
                        std::fprintf(stderr, " %llx", (unsigned long long)reinterpret_cast<const uint64_t *>(v[1].Reg64)[n]);
                std::fputc('\n', stderr);
            }
            continue;
        }
        if (out.ExitReason == WHvRunVpExitReasonCanceled && vp_slots[vp].kick_pending.load()) {
            // Stopped inside its own edit of the tables: the kick waits for the edit's end (after_tables_release).
            if (own_vm_side_holds_tables()) vp_slots[vp].kick_deferred.store(true, std::memory_order_release);
            else if (vp_slots[vp].kick_pending.exchange(false) && vp_kick_fn) {
                vp_slots[vp].host_at.store(__LINE__);
                vp_kick_fn(vp_kick_opaque, out.VpContext.Rip);
            }
            vp_slots[vp].host_at.store(__LINE__);
            continue;
        }
        // A kick's cancel that came after an earlier kick's exit took its flag (kicks coalesce): nothing to do. The
        // first VP's cancels are also the hybrid timer's and the profiler's, below.
        if ((vp || (!dynamic.handler && !profile.file)) && out.ExitReason == WHvRunVpExitReasonCanceled &&
            !InterlockedCompareExchange(&deadline.expired, 0, 0))
            continue;
        if (!vp && out.ExitReason == WHvRunVpExitReasonCanceled && InterlockedExchange(&dynamic.fired, 0)) {
            ++dynamic.handled;
            const uint64_t next = dynamic.handler
                ? dynamic.handler(dynamic.opaque, out.VpContext.Rip, host_to_guest(__rdtsc()),
                                 timer_registers{})
                : 0;
            const uint64_t current = dynamic.target, watchdog = next > dynamic.grace ? next - dynamic.grace : 1;
            if (next) dynamic.target = current && current < watchdog ? current : watchdog;
            continue;
        }
        if (out.ExitReason == WHvRunVpExitReasonCanceled && dynamic.handler && !profile.file &&
            !InterlockedCompareExchange(&deadline.expired, 0, 0)) {
            ++dynamic.stale;
            continue;
        }
        if (out.ExitReason == WHvRunVpExitReasonCanceled && profile.file &&
            !InterlockedCompareExchange(&deadline.expired, 0, 0)) {
            if (!sampling) continue;
            const WHV_REGISTER_NAME sample_names[] = {WHvX64RegisterRip, WHvX64RegisterRsp,
                WHvX64RegisterRax, WHvX64RegisterRcx, WHvX64RegisterRdx, WHvX64RegisterRbx,
                WHvX64RegisterRbp, WHvX64RegisterRsi, WHvX64RegisterRdi, WHvX64RegisterR8,
                WHvX64RegisterR9, WHvX64RegisterR10, WHvX64RegisterR11, WHvX64RegisterR12,
                WHvX64RegisterR13, WHvX64RegisterR14, WHvX64RegisterR15};
            WHV_REGISTER_VALUE sample_values[17]{};
            if (!ok(WHvGetVirtualProcessorRegisters(state.partition, vp, sample_names,
                profile.stacks ? 17 : 2, sample_values), "sample VP")) return -1;
            FILETIME timestamp{};
            GetSystemTimePreciseAsFileTime(&timestamp);
            const uint64_t ticks = (uint64_t(timestamp.dwHighDateTime) << 32) | timestamp.dwLowDateTime;
            const uint64_t unix_ns = (ticks - UINT64_C(116444736000000000)) * 100;
            std::fprintf(profile.file, "%llu,0x%llx,0x%llx,%u,%llu",
                (unsigned long long)(state.entries - 1), (unsigned long long)sample_values[0].Reg64,
                (unsigned long long)sample_values[1].Reg64, tl_fault.in_fault, (unsigned long long)unix_ns);
            if (profile.stacks) {
                std::array<uint64_t, 17> registers{};
                constexpr unsigned indices[]{2, 3, 4, 5, 1, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 0};
                for (unsigned n = 0; n < 17; ++n) registers[n] = sample_values[indices[n]].Reg64;
                const auto trace = capture_profile_stack(registers);
                std::fprintf(profile.file, ",%s,", trace.stop);
                for (unsigned n = 0; n < trace.count; ++n) std::fprintf(profile.file, "%s0x%llx", n ? ";" : "",
                    static_cast<unsigned long long>(trace.pcs[n]));
            }
            std::fputc('\n', profile.file);
            ++profile.samples;
            continue;
        }
        const bool port_exit = out.ExitReason == WHvRunVpExitReasonX64IoPortAccess;
        if (port_exit && out.IoPortAccess.PortNumber == 0xE8 &&
            out.VpContext.Rip == reinterpret_cast<uintptr_t>(&whp_payload_return)) {
            WHV_REGISTER_VALUE result{};
            const WHV_REGISTER_NAME name = WHvX64RegisterRax;
            if (!ok(WHvGetVirtualProcessorRegisters(state.partition, vp, &name, 1, &result), "read payload result")) return -1;
            measurement.completed = true;
            measurement.result = static_cast<int>(result.Reg64);
            running.returned = true;
            return static_cast<int>(result.Reg64);
        }
        if (port_exit && out.IoPortAccess.PortNumber == 0xE9 &&
            out.VpContext.Rip == reinterpret_cast<uintptr_t>(&whp_service_exit)) {
            const uint64_t service_started = measurement.active ? profile_now_ns() : 0;
            WHV_REGISTER_NAME service_names[] = {WHvX64RegisterRcx, WHvX64RegisterRdx};
            WHV_REGISTER_VALUE service_values[2]{};
            if (!ok(WHvGetVirtualProcessorRegisters(state.partition, vp, service_names, 2, service_values), "read service request")) return -1;
            const auto id = service_values[0].Reg64;
            const auto request = service_values[1].Reg64;
            if (id >= state.services.size()) return -1;
            const auto &service = state.services[id];
            const auto *s = find_span(request, service.request_bytes);
            if (!service.invoke || !s || !s->writable) return -1;
            vp_slots[vp].service_word.store(*reinterpret_cast<const uint64_t *>(request), std::memory_order_relaxed);
            vp_slots[vp].in_service.store(id + 1, std::memory_order_relaxed);
            const uint64_t invoked = __rdtsc();
            const int result = service.invoke(service.opaque, reinterpret_cast<void *>(request));
            const uint64_t spent = __rdtsc() - invoked;
            if (id < state.ticks_by_service.size()) state.ticks_by_service[id].fetch_add(spent, std::memory_order_relaxed);
            state.service_ticks[vp].fetch_add(spent, std::memory_order_relaxed);
            state.service_calls[vp].fetch_add(1, std::memory_order_relaxed);
            vp_slots[vp].in_service.store(0, std::memory_order_relaxed);
            state.services_called++;
            if (id < state.calls_by_service.size()) state.calls_by_service[id].fetch_add(1, std::memory_order_relaxed);
            if (const uint64_t now = GetTickCount64(); now - deadline_scheduled_at >= 1000) {
                deadline_scheduled_at = now;
                SetThreadpoolTimer(deadline.timer, &due_time, 60000, 0);
            }
            const bool flush = state.tables.host_invalidation_pending();
            const auto continuation = flush ? &whp_service_return_flush : &whp_service_return;
            if (!set_scalar(WHvX64RegisterRax, static_cast<uint64_t>(result)) ||
                !set_scalar(WHvX64RegisterRip, reinterpret_cast<uintptr_t>(continuation))) return -1;
            state.tables.acknowledge_host_invalidation();
            state.service_flushes += flush;
            measurement.note_service(id, service_started);
            continue;
        }
        std::fprintf(stderr, "[whp] unexpected exit=%x pc=%llx\n", unsigned(out.ExitReason),
                     static_cast<unsigned long long>(out.VpContext.Rip));
        if (out.ExitReason == WHvRunVpExitReasonMemoryAccess)
            for (size_t i = 0; i != state.span_count; ++i) {
                const auto &s = state.spans[i];
                if (out.MemoryAccess.Gpa - s.physical >= s.bytes) continue;
                const uintptr_t host = s.address + (out.MemoryAccess.Gpa - s.physical);
                std::fprintf(stderr, "[whp] resident code touched %p: %s\n", reinterpret_cast<void *>(host),
                             lazy_region_of(host, 1) ? "reserved, never committed (commit_memory)"
                                                     : "no host memory behind it");
            }
        const WHV_REGISTER_NAME live_names[]{WHvX64RegisterRax, WHvX64RegisterRcx,
            WHvX64RegisterRdx, WHvX64RegisterRbx, WHvX64RegisterRsp, WHvX64RegisterRbp,
            WHvX64RegisterRsi, WHvX64RegisterRdi, WHvX64RegisterR8, WHvX64RegisterR9,
            WHvX64RegisterR10, WHvX64RegisterR11, WHvX64RegisterR12, WHvX64RegisterR13,
            WHvX64RegisterR14, WHvX64RegisterR15};
        WHV_REGISTER_VALUE live_values[16]{};
        if (SUCCEEDED(WHvGetVirtualProcessorRegisters(state.partition, vp, live_names, 16, live_values))) {
            for (unsigned n = 0; n < 16; ++n)
                std::fprintf(stderr, "[whp] live gpr[%u]=%llx\n", n,
                             (unsigned long long)live_values[n].Reg64);
            // The words at RSP (at a handler's entry: the vector's word and the hardware frame) and CR2.
            const uint64_t rsp = live_values[4].Reg64;
            // At whp_unhandled RSP is the declined fault's context: its pc, error word and address.
            if (out.VpContext.Rip == reinterpret_cast<uintptr_t>(&whp_unhandled) && find_span(rsp, sizeof(fault_context))) {
                const auto &declined = *reinterpret_cast<const fault_context *>(rsp);
                std::fprintf(stderr, "[whp] VP %u: a fault no handler took: pc %llx error %llx address %llx\n", vp,
                             static_cast<unsigned long long>(declined.pc), static_cast<unsigned long long>(declined.error),
                             static_cast<unsigned long long>(declined.address));
            }
            if (find_span(rsp, 64)) {
                const auto *words = reinterpret_cast<const uint64_t *>(rsp);
                std::fprintf(stderr, "[whp] VP %u words at rsp:", vp);
                for (unsigned n = 0; n < 8; ++n) std::fprintf(stderr, " %llx", (unsigned long long)words[n]);
                std::fputc('\n', stderr);
            }
            for (unsigned v = 0; v < max_vps; ++v)
                if (const uint64_t in = vp_slots[v].in_service.load())
                    std::fprintf(stderr, "[whp] VP %u is in host service %llu (its request's first word %llx)\n", v,
                                 static_cast<unsigned long long>(in - 1), static_cast<unsigned long long>(vp_slots[v].service_word.load()));
            std::fprintf(stderr, "[whp] VP %u (TEB %p): the tables' lock held by TEB %llx from %llx\n", vp, static_cast<void *>(NtCurrentTeb()),
                         static_cast<unsigned long long>(state.tables.lock_owner()),
                         static_cast<unsigned long long>(state.tables.lock_owner_site.load()));
            WHV_REGISTER_NAME cr_names[]{WHvX64RegisterCr2, WHvX64RegisterCr0, WHvX64RegisterXCr0, WHvX64RegisterCr4};
            WHV_REGISTER_VALUE cr_values[4]{};
            if (SUCCEEDED(WHvGetVirtualProcessorRegisters(state.partition, vp, cr_names, 4, cr_values)))
                std::fprintf(stderr, "[whp] VP %u cr2=%llx cr0=%llx xcr0=%llx cr4=%llx\n", vp, (unsigned long long)cr_values[0].Reg64,
                             (unsigned long long)cr_values[1].Reg64, (unsigned long long)cr_values[2].Reg64,
                             (unsigned long long)cr_values[3].Reg64);
        }
        if (out.VpContext.Rip >= 64 && find_span(out.VpContext.Rip - 64, 192)) {
            const auto *bytes = reinterpret_cast<const unsigned char *>(out.VpContext.Rip - 64);
            std::fprintf(stderr, "[whp] live code@%llx=", (unsigned long long)(out.VpContext.Rip - 64));
            for (unsigned n = 0; n < 192; ++n) std::fprintf(stderr, "%02x", bytes[n]);
            std::fputc('\n', stderr);
        }
        if (out.ExitReason == WHvRunVpExitReasonException) {
            std::fprintf(stderr, "[whp] exception vector=%u error=%x\n",
                         unsigned(out.VpException.ExceptionType), unsigned(out.VpException.ErrorCode));
            // Its TSS's IST pointers (a double fault where one is 0), and its GDT descriptor's base.
            uint64_t ist1, ist2, d0, d1;
            std::memcpy(&ist1, reinterpret_cast<const void *>(tss_of(vp) + 36), 8);
            std::memcpy(&ist2, reinterpret_cast<const void *>(tss_of(vp) + 44), 8);
            std::memcpy(&d0, state.arena + 24 + 16 * vp, 8);
            std::memcpy(&d1, state.arena + 32 + 16 * vp, 8);
            std::fprintf(stderr, "[whp] VP %u TSS %llx: IST1 %llx IST2 %llx; descriptor %016llx %016llx\n", vp,
                         (unsigned long long)tss_of(vp), (unsigned long long)ist1, (unsigned long long)ist2,
                         (unsigned long long)d0, (unsigned long long)d1);
        }
        HMODULE module{};
        wchar_t module_path[512]{};
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(tl_fault.has_fault ? tl_fault.last_fault.pc : out.VpContext.Rip), &module)) {
            GetModuleFileNameW(module, module_path, 512);
            std::fprintf(stderr, "[whp] module=%ls rva=%llx\n", module_path,
                (unsigned long long)((tl_fault.has_fault ? tl_fault.last_fault.pc : out.VpContext.Rip) - reinterpret_cast<uintptr_t>(module)));
        }
        if (tl_fault.has_fault) {
            std::fprintf(stderr, "[whp] callback handled=%u\n", tl_fault.last_fault_handled);
            const auto &c = tl_fault.last_fault;
            std::fprintf(stderr, "[whp] fault pc=%llx address=%llx error=%llx sp=%llx\n",
                (unsigned long long)c.pc, (unsigned long long)c.address,
                (unsigned long long)c.error, (unsigned long long)c.gpr[rsp]);
            for (unsigned i = 0; i < 16; ++i)
                std::fprintf(stderr, "[whp] fault gpr[%u]=%llx\n", i,
                    (unsigned long long)c.gpr[i]);
            if (c.pc >= 32 && find_span(c.pc - 32, 96)) {
                const auto *bytes = reinterpret_cast<const unsigned char *>(c.pc - 32);
                std::fprintf(stderr, "[whp] fault code@%llx=", (unsigned long long)(c.pc - 32));
                for (unsigned i = 0; i < 96; ++i) std::fprintf(stderr, "%02x", bytes[i]);
                std::fprintf(stderr, "\n");
            }
            const auto stack = c.gpr[rsp];
            if (find_span(stack, 32 * sizeof(uint64_t))) {
                const auto *words = reinterpret_cast<const uint64_t *>(stack);
                for (unsigned i = 0; i < 32; ++i) {
                    std::fprintf(stderr, "[whp] stack-word+%x=%llx\n", i * 8, (unsigned long long)words[i]);
                    HMODULE owner{};
                    wchar_t name[512]{};
                    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(words[i]), &owner)) {
                        GetModuleFileNameW(owner, name, 512);
                        std::fprintf(stderr, "[whp] stack+%x value=%llx module=%ls rva=%llx\n",
                            i * 8, (unsigned long long)words[i], name,
                            (unsigned long long)(words[i] - reinterpret_cast<uintptr_t>(owner)));
                    }
                }
            }
        }
        return -1;
    }
}

void hold_edits(bool on) { state.tables.hold(on); }
void window_used(const void *address, size_t bytes, uint32_t users, uint32_t me) {
    state.tables.hold(true);
    const auto begin = reinterpret_cast<uintptr_t>(address);
    window_user_vps[me & 31] = tl_vp == ~0u ? every_vp : 1u << tl_vp;
    uint32_t vps = 0;
    for (unsigned n = 0; n < 32; ++n)
        if (users >> n & 1) vps |= window_user_vps[n];
    unsigned i = 0;
    while (i < windows_known && windows[i].begin != begin) ++i;
    if (i < windows.size()) { // (else not known: every VP's)
        if (i == windows_known) {
            for (window_users &w : windows) // (one that was there before it, let go since)
                if (w.begin < begin + bytes && begin < w.end) w = {};
            windows[i] = {begin, begin + bytes, 0}, ++windows_known;
        }
        windows[i].vps = vps;
        // What this VP's TLB holds of the window from before (only a walk ahead of its code can have put it there) goes.
        if (users >> (me & 31) & 1) {
            if (resident()) flush_this_tlb();
            else if (tl_vp != ~0u) vp_slots[tl_vp].flush_requested.store(true, std::memory_order_release);
        }
    }
    state.tables.hold(false);
}
vp_stats get_vp_stats() {
    return {state.flushed_inside.load(), state.remote_invalidations_alone.load(), state.remote_invalidations.load(), state.flushes_sent.load(), state.entry_flushes.load(), 0};
}
memory_stats get_memory_stats() { return {state.faults, state.mappings, state.tables.used_bytes(), state.service_flushes}; }
uint64_t generation() { return vm_generation; }
bool initialized() { return state.initialized; }

bool add_runtime_modules() {
    // kernel32: a thread_local with a destructor registers it through mingw's
    // __mingw_cxa_thread_atexit, which calls TlsGetValue/TlsSetValue (user-mode TEB access).
    for (const wchar_t *name : {L"ucrtbase.dll", L"kernelbase.dll", L"kernel32.dll", L"ntdll.dll",
                                L"libc++.dll", L"libunwind.dll"}) {
        if (HMODULE module = GetModuleHandleW(name); module && !add_module(module)) return false;
    }
    return add_memory(reinterpret_cast<void *>(0x7ffe0000), 4096, false);
}

bool shutdown() {
    // (A guest left mid-run: the other VPs' threads are on their way out.)
    for (const uint64_t began = GetTickCount64(); guest_abandoned.load() && runs_inside.load() && GetTickCount64() - began < 1000;) Sleep(1);
    if (state.running || runs_inside.load()) return false;
    const std::lock_guard alone(asking);
    if (dynamic.calibration.unreported && console_diagnostics && dynamic.hz)
        std::fprintf(stderr, "[whp-hybrid] resident counter offset=%lld (VP register said %lld, "
                             "host call %.1f us)\n", static_cast<long long>(dynamic.calibration.offset),
                     static_cast<long long>(dynamic.calibration.register_offset),
                     dynamic.calibration.span * 1e6 / dynamic.hz);
    dynamic.calibration.unreported = false;
    wakes_open = false;
    while (wakes_under_way.load()) SwitchToThread();
    ahead.stop();
    bool good = true;
    if (dynamic.thread) {
        dynamic.stop = 1;
        dynamic.target = ~uint64_t{0};
        WaitForSingleObject(dynamic.thread, 2000);
        CloseHandle(dynamic.thread);
        dynamic.thread = {};
        dynamic.handler = {};
        if (console_diagnostics)
            std::fprintf(stderr, "[whp-hybrid] stops=%llu handled=%llu stale=%llu waits=%llu "
                                 "checkpoint-arms=%llu checkpoint-hits=%llu\n",
                (unsigned long long)dynamic.stops, (unsigned long long)dynamic.handled,
                (unsigned long long)dynamic.stale, (unsigned long long)dynamic.waits,
                (unsigned long long)guards[0].arms, (unsigned long long)guards[0].hits);
    }
    if (state.vp && console_diagnostics) {
        WHV_PROCESSOR_RUNTIME_COUNTERS runtime_counters{};
        const HRESULT runtime_rc = WHvGetVirtualProcessorCounters(state.partition, 0,
            WHvProcessorCounterSetRuntime, &runtime_counters, sizeof(runtime_counters), nullptr);
        if (SUCCEEDED(runtime_rc))
            std::fprintf(stderr, "[whp-runtime] total-ms=%.3f hypervisor-ms=%.3f\n",
                runtime_counters.TotalRuntime100ns / 10000.0, runtime_counters.HypervisorRuntime100ns / 10000.0);
        else std::fprintf(stderr, "[whp-runtime] counters unavailable HRESULT=%08lx\n", (unsigned long)runtime_rc);
        WHV_PROCESSOR_ACTIVITY_COUNTERS activity{};
        if (SUCCEEDED(WHvGetVirtualProcessorCounters(state.partition, 0,
                WHvProcessorCounterSetIntercepts, &activity, sizeof(activity), nullptr))) {
            const auto report = [](const char *name, const WHV_PROCESSOR_INTERCEPT_COUNTER &counter) {
                std::fprintf(stderr, "[whp-intercepts] %s count=%llu time-ms=%.3f\n", name,
                    (unsigned long long)counter.Count, counter.Time100ns / 10000.0);
            };
            report("page-invalidations", activity.PageInvalidations);
            report("control-registers", activity.ControlRegisterAccesses);
            report("page-faults", activity.PageFaultIntercepts);
            report("nested-page-faults", activity.NestedPageFaultIntercepts);
            report("halt", activity.HaltInstructions);
            report("other", activity.OtherIntercepts);
        }
        if (const guard_state &g = guards[fpu_guard_index]; g.page && g.handler == &fpu_guard_fault)
            std::fprintf(stderr, "[whp-fpu-guard] protects=%llu late-opens=%llu hits=%llu\n",
                         (unsigned long long)g.arms, (unsigned long long)g.late_opens,
                         (unsigned long long)g.hits);
    }
    const bool counted = state.partition && console_diagnostics;
    if (state.vp) good = ok(WHvDeleteVirtualProcessor(state.partition, 0), "delete VP") && good;
    for (unsigned vp = 1; vp < max_vps; ++vp) {
        vp_slot &slot = vp_slots[vp];
        if (slot.created) good = ok(WHvDeleteVirtualProcessor(state.partition, vp), "delete VP") && good;
        slot.created = false;
        if (slot.stacks) VirtualFree(slot.stacks, 0, MEM_RELEASE);
        slot.stacks = nullptr;
    }
    for (auto &slot : vp_slots) {
        if (slot.event) CloseHandle(slot.event);
        slot.event = nullptr;
        slot.woken.store(false);
        slot.kick_pending.store(false);
        slot.deadline.store(0);
    }
    vps_bound.store(1);
    vp0_taken.store(false);
    tl_vp = ~0u;
    tl_thread_attached = false;
    if (state.partition) good = ok(WHvDeletePartition(state.partition), "delete partition") && good;
    if (!good) return false;
    if (state.pool) VirtualFree(state.pool, 0, MEM_RELEASE);
    if (state.arena) VirtualFree(state.arena, 0, MEM_RELEASE);
    if (counted) {
        std::fprintf(stderr, "[whp] entries=%llu resident-faults=%llu host-services=%llu table-bytes=%zu\n",
            (unsigned long long)state.entries, (unsigned long long)state.faults,
            (unsigned long long)state.services_called, state.tables.used_bytes());
        std::fprintf(stderr, "[whp] service timer: %llu arms (%llu the same deadline again, %llu later ones left to an "
                             "earlier arm), %llu interrupts (%llu early, %llu no longer wanted), %llu waits, %llu halts\n",
                     (unsigned long long)apic.stats.arms, (unsigned long long)apic.stats.same_arms,
                     (unsigned long long)apic.stats.lazy_arms, (unsigned long long)apic.stats.interrupts,
                     (unsigned long long)apic.stats.early_fires, (unsigned long long)apic.stats.unwanted_fires,
                     (unsigned long long)apic.stats.waits, (unsigned long long)apic.stats.halts);
        std::fprintf(stderr, "[whp] kicks: %llu taken inside the VM, %llu through the host, %llu joined one not taken yet\n",
                     (unsigned long long)apic.stats.kicks_in_vm, (unsigned long long)apic.stats.kicks_by_host,
                     (unsigned long long)apic.stats.kicks_joined);
        if (const uint64_t n = put_back.load())
            std::fprintf(stderr, "[whp] exceptions delivered after a stop for a TLB flush, put back where they were: %llu\n", (unsigned long long)n);
        std::fprintf(stderr, "[whp] host services by id:");
        for (size_t i = 0; i != state.calls_by_service.size(); ++i)
            if (const uint64_t n = state.calls_by_service[i].load())
                std::fprintf(stderr, " %zu:%llu (%.0f ms)", i, (unsigned long long)n,
                             1e3 * static_cast<double>(state.ticks_by_service[i].load()) / static_cast<double>(dynamic.hz ? dynamic.hz : 1));
        std::fprintf(stderr, "\n");
        std::fprintf(stderr, "[whp] host-service-tlb-flushes=%llu fills=%llu fill-bytes=%llu remote-invalidations=%llu by flush vectors (%llu sent), %llu by stops (and %llu with no other VP awake)\n",
            (unsigned long long)state.service_flushes, (unsigned long long)state.fills,
            (unsigned long long)state.fill_bytes, (unsigned long long)state.flushed_inside.load(), (unsigned long long)state.flushes_sent.load(),
            (unsigned long long)state.remote_invalidations.load(),
            (unsigned long long)state.remote_invalidations_alone.load());
        std::fprintf(stderr, "[whp] edits flushed for: %llu a window's users, %llu every VP\n", (unsigned long long)state.edits_of_windows.load(), (unsigned long long)state.edits_of_all.load());
        std::fprintf(stderr, "[whp] large-leaf-installs=%llu large-leaf-splits=%llu\n",
            (unsigned long long)state.tables.large_leaf_installs(), (unsigned long long)state.tables.large_leaf_splits());
        for (size_t i = 0, n = lazy_count.load(std::memory_order_acquire); i != n; ++i) {
            const auto &r = lazy_regions[i];
            size_t chunks = 0;
            for (const auto &word : r.committed) chunks += __builtin_popcountll(word.load(std::memory_order_relaxed));
            std::fprintf(stderr, "[whp] %s region %p + %zu MiB: %zu MiB committed on use\n",
                         r.protect == PAGE_EXECUTE_READWRITE ? "executable" : "data", reinterpret_cast<void *>(r.base),
                         r.bytes >> 20, chunks * (commit_chunk >> 20));
        }
    }
    profile.close();
    // The next VM's generations start anew, and it has no windows yet.
    for (flush_line &l : whp_flush_lines) l.seen.store(0), l.needed.store(0);
    windows_known = windows_last = 0;
    // Made again in place: the tables' lock and generation are atomics, which do not assign.
    state.~runtime();
    new (&state) runtime{};
    return true;
}
}



