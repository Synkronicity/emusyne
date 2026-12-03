#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "../../emusyne-lib/src/helpers/host_memory/fault_contexts.h"

namespace kvm {
using enum host_memory::x86_64_gpr;
using fault_context = host_memory::x86_64_fault_context;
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
bool shutdown();
uint64_t generation();
bool initialized();
struct memory_stats { uint64_t faults{}, mappings{}, table_bytes{}, service_flushes{}; };
memory_stats get_memory_stats();
bool add_runtime_modules();
extern "C" [[noreturn]] void kvm_resume_fault_context(const fault_context *);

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
                                       uint64_t pv_eoi_skips{}, arms_later{}, arms_earlier{}, arms_from_idle{}; };
bool resident_nap(uint64_t ticks);
bool set_resident_wake_handler(timer_handler handler, void *opaque);
void request_resident_wake(); // from any host thread: an MSI into the VM, KVM_SIGNAL_MSI
resident_timer_stats get_resident_timer_stats();
}
