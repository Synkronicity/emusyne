#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "../../emusyne-lib/src/helpers/host_memory/fault_contexts.h"

namespace kvm {
using enum host_memory::x86_64_gpr;
// A host whose XCR0 enables AVX-512's state (opmask, ZMM_Hi256, Hi16_ZMM: components 5-7) has glibc string
// functions that keep values in zmm16-31 and the k registers, and resident code calls them: a fault inside one,
// handled in C that calls them too, would come back to clobbered registers. There the fault entry saves those
// components (XSAVEC's compacted form) just below the context it fills, and every resume restores them; a
// context keeps its area with it wherever it is copied. Set once, before the VM first runs; elsewhere the area
// is never touched and the entry and exits are the plain ones.
extern "C" bool kvm_extended_state;
// Whether the CPU has AVX's state: the fault entries and exits keep the YMM upper halves, else _sse ones do without.
extern "C" bool kvm_avx;
// Each component's offset and size in the compacted area, 5 to 7, from CPUID leaf 0Dh.
extern "C" uint32_t kvm_extended_parts[3][2];
struct kvm_extended_holder {
    // 576 bytes of legacy region and header, then 64 + 512 + 1024 for the components; 64-byte aligned, as
    // XSAVEC needs. Only the header and the components in use are ever read or written.
    static constexpr size_t area_bytes = 2240;
    alignas(64) unsigned char area[area_bytes];
    kvm_extended_holder() {
        if (kvm_extended_state) std::memset(area + 512, 0, 64); // the header: nothing saved, XRSTOR gives init state
    }
    kvm_extended_holder(const kvm_extended_holder &other) {
        if (kvm_extended_state) take(other);
    }
    kvm_extended_holder &operator=(const kvm_extended_holder &other) {
        if (kvm_extended_state && this != &other) take(other);
        return *this;
    }
    // The header (XSTATE_BV, XCOMP_BV and its reserved bytes) and the components it marks as saved.
    void take(const kvm_extended_holder &other) {
        std::memcpy(area + 512, other.area + 512, 64);
        uint64_t saved;
        std::memcpy(&saved, other.area + 512, sizeof saved);
        for (unsigned n = 0; n < 3; ++n)
            if (saved & (uint64_t{32} << n))
                std::memcpy(area + kvm_extended_parts[n][0], other.area + kvm_extended_parts[n][0], kvm_extended_parts[n][1]);
    }
};
// The context the fault entry fills, with the AVX-512 area just below it (kvm_entry.S: the entry puts the
// context part at RSP, under the hardware's frame, and the area at RSP - area_bytes).
struct alignas(64) kvm_fault_context : kvm_extended_holder, host_memory::x86_64_fault_context {};
static_assert(sizeof(kvm_extended_holder) == kvm_extended_holder::area_bytes);
static_assert(sizeof(kvm_fault_context) == 3200); // 2240 + 928, to a multiple of 64
using fault_context = kvm_fault_context;
// SysV keeps 128 bytes below RSP: the red zone.
constexpr uint64_t red_zone_bytes = 128;
// The faulting code continues in fn(argument) on its own stack, with C's floating point and
// CR0.TS clear; SysV's red zone left whole.
template<class T>
inline void resume_in_c(fault_context &context, T *argument, void (*fn)(T *)) {
    context.use_c_floating_point();
    context.gpr[rdi] = reinterpret_cast<uint64_t>(argument);
    context.resume_ts(false);
    context.pc = reinterpret_cast<uint64_t>(fn);
    context.gpr[rsp] = ((context.gpr[rsp] - red_zone_bytes - 48) & ~uint64_t{15}) - 8;
}

using fault_handler = bool (*)(void *, fault_context &);
struct host_service_handler {
    void *opaque{};
    size_t request_bytes{};
    int (*invoke)(void *, void *) noexcept {};
};
bool available();
bool initialize();
bool add_memory(void *address, size_t bytes, bool writable, bool executable = false);
bool add_module(const void *symbol);
bool add_object(void *address, size_t bytes, bool writable = true);
bool attach_current_thread();
bool set_fault_handler(void *opaque, fault_handler handler);
bool set_host_service(unsigned id, host_service_handler handler);
int call_host_service(unsigned id, void *request);
bool map_memory(uint64_t va, const void *backing, size_t bytes, bool writable);
bool protect_memory(uint64_t va, size_t bytes, bool readable, bool writable);
bool unmap_memory(uint64_t va, size_t bytes);
bool fill_memory(uint64_t address);
// Linux commits on first touch.
bool add_lazy_region(void *address, size_t bytes, bool executable);
uint32_t commit_memory(void *address, size_t bytes);
bool resident();
// On Linux FS is the host thread's glibc TLS.
bool fsgsbase();
// Reserve [64 KiB, 64 GiB) of the process: [0, 64 KiB) below mmap_min_addr.
bool claim_low_va();
bool set_shared_pages_out(bool out);
int enter(int (*fn)(void *), void *arg);
// A guest left mid-run (enter failed inside its run): why; null while none was. el1::abandoned_reason.
const char *abandoned_reason();
// The guest left mid-run from outside the VM: every VP's run ended, its thread asked until it is out, `patience_ms` at most. How many
// are still inside then (a thread in a host call that does not end). No machine runs in this process after it.
unsigned abandon(const char *reason, unsigned patience_ms);
bool shutdown();
uint64_t generation();
bool initialized();
struct memory_stats { uint64_t faults{}, mappings{}, table_bytes{}, service_flushes{}; };
memory_stats get_memory_stats();
bool add_runtime_modules();
// The exits take the context part; kvm_resume_fault_context_extended restores the AVX-512 area below it too.
// Resume through resume_fault_context, which picks the one the host needs.
extern "C" [[noreturn]] void kvm_resume_fault_context(const host_memory::x86_64_fault_context *);
extern "C" [[noreturn]] void kvm_resume_fault_context_extended(const host_memory::x86_64_fault_context *);
extern "C" [[noreturn]] void kvm_resume_fault_context_sse(const host_memory::x86_64_fault_context *);
[[noreturn]] inline void resume_fault_context(const fault_context *context) {
    if (kvm_extended_state) kvm_resume_fault_context_extended(context);
    if (!kvm_avx) kvm_resume_fault_context_sse(context);
    kvm_resume_fault_context(context);
}

// KVM's dirty logging: pages are write-protected, so the VM's first write costs an in-kernel
// fault and the rest run as before.
bool log_writes(const void *base, size_t bytes);
bool fetch_writes(uint64_t *bits, size_t pages, bool *all);
bool rearm_writes(const uint64_t *bits, size_t pages);
void mark_all_written();
struct write_log_stats { bool on{}; uint64_t host_marks{}, host_all_marks{}; };
write_log_stats get_write_log_stats();

// User-space exits cost ~6x an in-kernel one under SteamOS's vmscape mitigation.
struct exit_stats { uint64_t forwarded_syscalls{}, host_services{}, fills{}, exits{}; };
exit_stats get_exit_stats();
void count_syscalls_by_number(uint64_t *counts, size_t n);

struct timer_registers {
    fault_context *context{};
    uint64_t get(unsigned n) const;
    void set(unsigned n, uint64_t value) const;
    bool protect_checkpoint() const;
    bool protect_guard(unsigned index) const;
};
using timer_handler = uint64_t (*)(void *opaque, uint64_t pc, uint64_t counter,
                                   const timer_registers &registers);
bool set_timer_handler(timer_handler handler, void *opaque);
using checkpoint_handler = bool (*)(void *opaque, uint64_t address, fault_context &context);
// A vCPU's guard pages, as el1's (one VP here: vCPU 0's): up to guard_pages, each with its own
// handler and opaque; index 0 is the checkpoint, and the calls named for the checkpoint are index
// 0's. A store to one, once protected, faults to its handler, given the fault address and a
// context it may change. The runtime keeps only each page's address: the caller places the page
// (x86 right before its CPU state), so a check stays one store at a fixed offset from the state
// pointer. Registering a page opens the one it replaces.
constexpr unsigned guard_pages = 4;
bool set_guard_page(unsigned vcpu, unsigned index, void *page, checkpoint_handler handler, void *opaque);
bool set_checkpoint_page(unsigned vcpu, void *page, checkpoint_handler handler, void *opaque);
bool set_checkpoint_page(void *page, checkpoint_handler handler, void *opaque);
// From guest code, or from the timer handler (timer_registers::protect_guard).
bool protect_guard(unsigned index);
bool protect_checkpoint();
void unprotect_guard(unsigned index);
void unprotect_checkpoint();
// One VP: 0.
unsigned current_vcpu();
// The FPU guard: guard index 1, its store the fault handler's, tagged fault_context::fpu_guard.
// protect_fpu_guard(false) leaves the page protected: its next store opens it (a late open). A
// protect asked before the page is mapped applies once it is.
constexpr unsigned fpu_guard_index = 1;
bool set_fpu_guard_page(void *page);
void protect_fpu_guard(bool protect);
struct fpu_guard_stats { uint64_t protects{}, hits{}, late_opens{}; };
fpu_guard_stats get_fpu_guard_stats();
uint64_t guest_counter();
uint64_t guest_counter_frequency();
void host_wait_for_change(const volatile uint64_t *word, uint64_t seen, uint32_t us);
void schedule_service_timer(uint64_t compare);
void unschedule_service_timer();
void wait_until(uint64_t counter);
const volatile uint64_t *service_timer_target();

// The VM's in-kernel local APIC: waits halt the vCPU inside the kernel, no user-space exit.
bool set_resident_timer_handler(timer_handler handler, void *opaque);
void resident_schedule_service_timer(uint64_t compare);
void resident_unschedule_service_timer();
void resident_wait_until(uint64_t counter);
void resident_halt_until_event(uint64_t counter, const volatile bool *woken);
struct resident_timer_stats { uint64_t interrupts{}, arms{}, waits{}, halts{}, refused_checkpoints{},
                                       checkpoint_arms{}, checkpoint_hits{}, naps{}, same_arms{},
                                       wakes{}, wakes_requested{};
                                       uint64_t pv_eoi_skips{}, arms_later{}, arms_earlier{}, arms_from_idle{};
                                       uint64_t kicks_in_vm{}, kicks_by_host{}, kicks_joined{};
                                       uint64_t lazy_arms{}, early_fires{}, unwanted_fires{}; };
bool resident_nap(uint64_t ticks);
bool set_resident_wake_handler(timer_handler handler, void *opaque);
void request_resident_wake(); // from any host thread: an MSI into the VM, KVM_SIGNAL_MSI
resident_timer_stats get_resident_timer_stats();

// ---- Several VPs (the Xbox 360's machine thread and its eight workers): whp_runtime.h's names, with their meanings.
// Each thread that enters runs on a vCPU of its own: the first to enter unprepared on VP 0, the threads prepared beforehand
// (prepare_vcpu_thread) from 1. A VP after the first has its own TSS, IST stacks and run stack; the GDT, the IDT, the page
// tables and the services are the VM's. With one VP (the PC and the Xbox) nothing here runs and the calls above are as
// they were.
constexpr unsigned max_vps = 16;
// A thread that will enter while another VP runs: its vCPU made and the thread bound to it now.
bool prepare_vcpu_thread();
// The calling thread's VP (0 before it is bound).
unsigned current_vp();
// The VPs' counter as a host thread reads it, and its rate: the guest's TSC is the host's (offset 0), so nothing to measure.
bool counter_ready();
uint64_t counter_hz();
uint64_t host_counter();
void calibrate_counter_in_vm();
// Per-VP sleeps, wakes and kicks: a sleep waits on the host (a futex) until a wake or the VP's deadline (the counter's, 0
// none); a wake that comes first ends the next sleep at once. A kick runs the resident kick handler on the target, inside
// the VM (the wake vector through the local APICs); where it cannot (no resident handler, the target's APIC not yet on),
// it stops the VP and runs the kick handler on the VP's own host side before it enters again.
void vp_sleep();
void vp_wake(unsigned vp);
bool vp_kick(unsigned vp);
void vp_set_deadline(uint64_t counter);
void set_vp_kick_handler(void (*fn)(void *opaque, uint64_t pc), void *opaque);
bool set_resident_kick_handler(timer_handler handler, void *opaque);
// fn(context) on the host, outside the VM (from resident code through a host service; otherwise at once). -1 when the
// service cannot run it.
int run_on_host(int (*fn)(void *), void *context);
void note_progress();
// Memory the process mapped since the VM started, given to it while VPs run (it is also filled at its first touch).
bool register_allocations_while_running();
// This VP's local APIC software-enabled (from inside, before it waits or is woken: a disabled one takes no IPI).
void prepare_resident_vp();
// Per-VP guard pages: a write to an armed one calls its handler on that VP. protect and unprotect are the calling thread's
// VP's (inside the VM, or from its host side). A page only its own VP stores to: no other VP's TLB is involved.
using vp_guard_handler = bool (*)(void *opaque, uint64_t address, fault_context &context);
constexpr unsigned vp_guard_count = 32;
bool set_vp_guard_page(unsigned vp, unsigned index, void *page, vp_guard_handler handler, void *opaque);
bool protect_vp_guard(unsigned index);
void unprotect_vp_guard(unsigned index);
// A stopped VP's general registers from its host side, by x86 encoding order (rax 0 ... r15 15).
uint64_t vp_register(unsigned vp, unsigned n);
void set_vp_register(unsigned vp, unsigned n, uint64_t value);
// Every VP's own local APIC timer (the handler is everyone's).
bool resident_timer_ready();
// Until a wake or an interrupt (the VP's timer's); a wake that came first ends it at once.
void resident_idle_until_woken();
void resident_woke();
// VP `vp`'s wake: sticky, and an IPI where it halts (from inside the ICR, from a host thread an MSI).
void resident_wake_vp(unsigned vp);
// Page-table edits seen by every VP: a present entry changed by one is flushed from the others' TLBs before the edit
// returns (each running VP stopped until it enters again with the tables' generation; one asleep at a hlt looks itself).
// Page-table edits between hold_edits(true) and hold_edits(false), by one thread, reach the other VPs together, before the second
// returns: one flush asked of each and waited for. The tables' lock is held between them, interrupts off inside the VM: briefly.
void hold_edits(bool on);
// A window of guest memory and its users from now on, a bit each by numbers of the caller's (under 32), `me` the calling VP's own:
// each calls before it first uses the window. An edit of its pages flushes only their VPs. One never named here is every VP's.
void window_used(const void *address, size_t bytes, uint32_t users, uint32_t me);
struct vp_stats { uint64_t remote_invalidations{}, remote_alone{}, remote_kicks{}, entry_flushes{}, guard_faults{}, guard_arms{}, host_flushes{}; };
vp_stats get_vp_stats();
}
