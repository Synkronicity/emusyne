#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "../../emusyne-lib/src/helpers/host_memory/fault_contexts.h"

namespace whp {
using enum host_memory::x86_64_gpr;
using fault_context = host_memory::x86_64_fault_context;
// The faulting code continues in fn(argument) on its own stack, with C's floating point and
// CR0.TS clear; room for a Win64 entry and its caller-owned shadow space.
template<class T>
inline void resume_in_c(fault_context &context, T *argument, void (*fn)(T *)) {
    context.use_c_floating_point();
    context.gpr[rcx] = reinterpret_cast<uint64_t>(argument);
    context.resume_ts(false);
    context.pc = reinterpret_cast<uint64_t>(fn);
    context.gpr[rsp] = ((context.gpr[rsp] - 48) & ~uint64_t{15}) - 8;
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
bool add_memory_uncovered(void *address, size_t bytes, bool writable);
bool add_module(const void *symbol);
bool add_object(void *address, size_t bytes, bool writable = true);
bool attach_current_thread();
// A thread that will enter while another VP runs: its VP made and the thread attached now, while none runs.
bool prepare_vcpu_thread();
// The VPs' counter as a host thread reads it, and its rate (calibrated once on the host; false where it cannot be).
bool counter_ready();
uint64_t counter_hz();
uint64_t host_counter();
// From inside the VM, once: the offset host threads read the counter through, measured against the VPs' RDTSC.
void calibrate_counter_in_vm();
// Per-VP sleeps, wakes and kicks (el1's): a sleep waits on the host until a wake or the VP's deadline (the
// counter's, 0 none); a wake that comes first ends the next sleep at once; a kick stops the VP and runs the handler on
// its own thread before it enters again.
void vp_sleep();
void vp_wake(unsigned vp);
bool vp_kick(unsigned vp);
void vp_set_deadline(uint64_t counter);
void set_vp_kick_handler(void (*fn)(void *opaque, uint64_t pc), void *opaque);
constexpr unsigned max_vps = 16;
// The calling thread's VP (0 before it is bound), and whether it is bound.
unsigned current_vp();
bool set_fault_handler(void *opaque, fault_handler handler);
bool set_host_service(unsigned id, host_service_handler handler);
int call_host_service(unsigned id, void *request);
bool map_memory(uint64_t va, const void *backing, size_t bytes, bool writable);
bool protect_memory(uint64_t va, size_t bytes, bool readable, bool writable);
bool unmap_memory(uint64_t va, size_t bytes);
bool fill_memory(uint64_t address);
// Memory reserved whole: a page committed after the mapping is the VM's as well, and one never
// committed stops the VM with a memory-access exit.
bool add_lazy_region(void *address, size_t bytes, bool executable);
uint32_t commit_memory(void *address, size_t bytes);
// Decommits the whole commit chunks inside the range; only with no partition. Returns the bytes decommitted.
size_t release_memory(void *address, size_t bytes);
uint32_t commit_host_memory(void *address, size_t bytes);
bool resident();
// fn(context) outside the VM, where Windows can be called: from resident code through a host service, otherwise at
// once. -1 when the service cannot run it.
int run_on_host(int (*fn)(void *), void *context);
// WHP_SYNC_STATS: run_on_host's calls by function, and a service's callers sampled (whp_sync.cpp's tables; 2 the time service's).
void report_host_functions();
void note_service_caller(unsigned table);
bool set_environment(const char *name, const char *value);
// CR4.FSGSBASE is on in the VP: code may WRFSBASE.
bool fsgsbase();
// The shared user and hypervisor pages: 0x7FFE0000, 0x7FFE8000.
bool claim_low_va();
// The host's shared pages: 0x7FFE0000, 0x7FFE8000.
bool set_shared_pages_out(bool out);
int enter(int (*fn)(void *), void *arg);
// A guest left mid-run (enter failed inside its run): why; null while none was. el1::abandoned_reason.
const char *abandoned_reason();
// The guest left mid-run from outside the VM: every VP's run ended, its thread asked until it is out, `patience_ms` at most. How many
// are still inside then (a thread in a host call that does not end). No machine runs in this process after it.
unsigned abandon(const char *reason, unsigned patience_ms);
void note_progress();
bool shutdown();
uint64_t generation();
bool initialized();
struct memory_stats { uint64_t faults{}, mappings{}, table_bytes{}, service_flushes{}; };
memory_stats get_memory_stats();
// Page-table edits between hold_edits(true) and hold_edits(false), by one thread, reach the other VPs together, before the second
// returns: one flush asked of each and waited for. The tables' lock is held between them, interrupts off inside the VM: briefly.
void hold_edits(bool on);
// From now on these users (the caller's own numbers, a bit each; `me` the calling VP's) are the only ones of a window of guest
// memory: an edit of its pages flushes their VPs alone. Each says so before it first uses the window.
void window_used(const void *address, size_t bytes, uint32_t users, uint32_t me);
// Edits the other VPs saw by their flush vectors (and the vectors sent) and by being stopped, those with no other awake, and the
// flushes at an entry (host_flushes: KVM's runtime alone has them).
struct vp_stats { uint64_t remote_invalidations{}, remote_alone{}, remote_kicks{}, flushes_sent{}, entry_flushes{}, host_flushes{}; };
vp_stats get_vp_stats();
bool add_runtime_modules();
// Whether the CPU has AVX: its fault entries and exits keep the YMM upper halves, else _sse ones do without. Set once,
// before the VP first runs. Resume through resume_fault_context, which picks the exit.
extern "C" bool whp_avx;
extern "C" [[noreturn]] void whp_resume_fault_context(const fault_context *);
extern "C" [[noreturn]] void whp_resume_fault_context_sse(const fault_context *);
[[noreturn]] inline void resume_fault_context(const fault_context *context) {
    if (!whp_avx) whp_resume_fault_context_sse(context);
    whp_resume_fault_context(context);
}

// RDTSC does not exit; WHvCancelRunVirtualProcessor stops the VP.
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
// On the host: asleep for `ns`, to within microseconds below 1 ms, half a millisecond above. Windows' own Sleep, which the C++
// library's sleep_for comes to, goes by the system's timer: 50 us asked for were 12 to 15 ms (1 to 2 with the timer raised).
void host_sleep(uint64_t ns);
void schedule_service_timer(uint64_t compare);
void unschedule_service_timer();
void wait_until(uint64_t counter);
const volatile uint64_t *service_timer_target();

// The VM's own local APIC, emulated by the hypervisor: a wait halts the VP inside the hypervisor
// until the timer fires. One-shots fire no sooner than ~100 us, the hypervisor's floor.
bool set_resident_timer_handler(timer_handler handler, void *opaque);
void resident_schedule_service_timer(uint64_t compare);
void resident_unschedule_service_timer();
void resident_wait_until(uint64_t counter);
void resident_halt_until_event(uint64_t counter, const volatile bool *woken);
struct resident_timer_stats { uint64_t interrupts{}, arms{}, waits{}, halts{}, refused_checkpoints{},
                                       checkpoint_arms{}, checkpoint_hits{}, naps{}, same_arms{},
                                       wakes{}, wakes_requested{}, lazy_arms{}, early_fires{}, unwanted_fires{}, kicks_in_vm{}, kicks_by_host{}, kicks_joined{}; };
bool resident_nap(uint64_t ticks);
bool set_resident_wake_handler(timer_handler handler, void *opaque);
// A kick taken inside the VM: another VP's vp_kick sends the wake vector through its local APIC, and the target's
// interrupt runs this with the interrupted context (the host's cancel and exit only where it cannot: WHP_HOST_KICKS=1
// always, a test switch).
bool set_resident_kick_handler(timer_handler handler, void *opaque);
void request_resident_wake();
// Every VP's own APIC timer (the handler is everyone's): this VP's APIC enabled from inside; a wait until woken or
// an interrupt; its wake cleared; another VP's wake (sticky, an IPI where it halts).
// The allocator's memory registered from a host thread while VPs run (new spans only).
bool register_allocations_while_running();
void prepare_resident_vp();
// Per-VP guard pages (el1's): a write to an armed one calls its handler on that VP. protect and unprotect are the
// calling thread's VP's (inside the VM, or from its host side).
using vp_guard_handler = bool (*)(void *opaque, uint64_t address, fault_context &context);
bool set_vp_guard_page(unsigned vp, unsigned index, void *page, vp_guard_handler handler, void *opaque);
bool protect_vp_guard(unsigned index);
void unprotect_vp_guard(unsigned index);
// A stopped VP's general registers from its host side, by x86 encoding order (rax 0 ... r15 15).
uint64_t vp_register(unsigned vp, unsigned n);
void set_vp_register(unsigned vp, unsigned n, uint64_t value);
bool resident_timer_ready();
void resident_idle_until_woken();
void resident_woke();
void resident_wake_vp(unsigned vp);
resident_timer_stats get_resident_timer_stats();
}
