// enter(): the vCPU binds to the thread it is called from.
#pragma once

#include <cstdint>
#include <array>
#include <cstddef>
#include "../../emusyne-lib/src/helpers/host_memory/fault_contexts.h"
#include "host_service_ids.h"

namespace host_memory { struct capabilities; struct host; }

namespace el1 {
const host_memory::capabilities &host_capabilities();
// This host's table of the host interface (services.h): HVF's, WHP's or KVM's; the process host's where
// none of them is built.
const host_memory::host &host_table();
// shot_png: writing a file allocates and frees through the host's malloc zones, whose free walks
// every zone's own metadata.
enum class host_service : uint32_t {
    glide_lfb = host_memory::service_id::glide_lfb,
    nvxx_flush = host_memory::service_id::nvxx_flush,
    shot_png = host_memory::service_id::shot_png,
    host_call = host_memory::service_id::host_call,
    count = host_memory::service_id::machine_count
};
struct host_call_request {
    int (*fn)(void *context){};
    void *context{};
};
struct host_service_handler {
    void *opaque{};
    size_t request_bytes{};
    int (*invoke)(void *, void *) noexcept {};
};
bool set_host_service(host_service service, host_service_handler handler);
// EL1_VCPU_SAMPLE=hz,dir: from on to off, every vCPU's PC and frame chain at exits forced hz times a
// second (in the VM), or what its thread does outside it, written to dir as vcpuN.csv with
// symbols.tsv (each address dladdr names) when sampling stops.
void vcpu_sampling(bool on);
int call_host_service(host_service service, void *request);
unsigned stage1_va_bits();
// ACTLR_EL1.EnTSO bit
bool set_tso_memory_model(bool enabled);
// Before the VM exists: how many threads will enter it, each on its own vCPU. One by default.
bool set_vcpu_count(unsigned count);
// A thread that will enter while another vCPU runs, set up for it beforehand where the host needs that (WHP: its VP
// made and the thread attached while no VP runs). True where nothing is needed.
bool prepare_vcpu_thread();

// The host CPU's (fault_contexts.h): AArch64 under HVF, x86-64 under WHP.
using fault_context = host_memory::host_fault_context;

enum class linear_fault_action : uint8_t {
    map_read,
    reflect,
    reject,
};

struct linear_fault_result {
    linear_fault_action action{linear_fault_action::reject};
    void *host_page{};
    uint32_t physical_page{};
    uint32_t fault_error{};
};

struct linear_memory_backend {
    void *opaque{};
    linear_fault_result (*fault)(void *opaque, uint32_t linear, bool write,
                                 const fault_context &context){};
    void (*resume)(void *opaque){};
    void (*reflect_entry)(void *opaque, uint32_t linear, uint32_t fault_error){};
};

bool set_linear_memory_backend(const linear_memory_backend *backend);

// Leave the original 128-byte red zone untouched.
struct resident_memory_backend {
    void *opaque{};
    bool (*fault)(void *opaque, uint64_t address, uint64_t syndrome,
                  fault_context &context){};
};
bool set_resident_memory_backend(const resident_memory_backend *backend);
extern "C" [[noreturn]] void el1_resume_fault_context(const fault_context *context);
// The faulting code continues in fn(argument) on its own stack. A normal C prologue must not
// overwrite the interrupted leaf's red zone.
template<class T>
inline void resume_in_c(fault_context &context, T *argument, void (*fn)(T *)) {
#if defined(_WIN32)
    // Win64: the argument in rcx, C's floating point, CR0.TS clear, and room for the entry's
    // shadow space below the interrupted code's stack (whp::resume_in_c's).
    context.use_c_floating_point();
    context.gpr[host_memory::rcx] = reinterpret_cast<uint64_t>(argument);
    context.resume_ts(false);
    context.pc = reinterpret_cast<uint64_t>(fn);
    context.gpr[host_memory::rsp] = ((context.gpr[host_memory::rsp] - 48) & ~uint64_t{15}) - 8;
#elif defined(__x86_64__)
    // System V: the argument in rdi, and the 128 bytes a leaf may keep below its stack left whole.
    context.use_c_floating_point();
    context.gpr[host_memory::rdi] = reinterpret_cast<uint64_t>(argument);
    context.resume_ts(false);
    context.pc = reinterpret_cast<uint64_t>(fn);
    context.gpr[host_memory::rsp] = ((context.gpr[host_memory::rsp] - 128 - 48) & ~uint64_t{15}) - 8;
#else
    context.gpr[0] = reinterpret_cast<uint64_t>(argument);
    context.pc = reinterpret_cast<uint64_t>(fn);
    context.sp -= 128;
#endif
}
// Both ends must be host-page aligned. Stage 2 maps whole host pages.
bool add_resident_memory_backing(void *host, size_t bytes);
bool add_resident_memory_window(void *address, size_t bytes);
bool map_resident_memory(uint64_t address, const void *backing, size_t bytes, bool writable);
bool protect_resident_memory(uint64_t address, size_t bytes, bool readable, bool writable);
bool unmap_resident_memory(uint64_t address, size_t bytes);
// HVF: from now on threads outside the VM edit the resident tables too (a host thread's setup), so every edit takes
// the tables' lock, one vCPU or several.
void allow_host_thread_edits();
bool map_resident_linear_page(uint32_t linear_page, const void *backing_page,
                              bool writable);
struct resident_memory_stats {
    uint64_t faults{}, mappings{}, table_bytes{};
};
resident_memory_stats get_resident_memory_stats();
void flush_linear_memory();
// Every table edit made outside the VM in effect on every vCPU before it returns (HVF: each vCPU in guest code has
// taken its pending invalidation; one outside it takes it before it runs guest code again). Elsewhere a no-op.
void settle_resident_edits();
void invalidate_linear_memory(uint32_t linear);
bool available();

// Real-time service timer: the EL1 virtual timer, CNTV_*; expiry stops the vCPU.
struct timer_registers {
    void *vcpu{};
    uint64_t get(unsigned n) const;
    void set(unsigned n, uint64_t value) const;
    bool protect_checkpoint() const;
    bool protect_guard(unsigned index) const;
    bool enter_in_place() const;
    // The vCPU's virtual timer as it stands (a stall watch's question): CNTV_CTL, CNTV_CVAL, the
    // counter, and whether the hypervisor holds it masked.
    void timer_state(uint64_t &ctl, uint64_t &cval, uint64_t &counter, bool &masked) const;
};
using timer_handler = uint64_t (*)(void *opaque, uint64_t pc, uint64_t counter,
                                   const timer_registers &registers);
void set_timer_handler(timer_handler handler, void *opaque);
using checkpoint_handler = bool (*)(void *opaque, uint64_t address, fault_context &context);
// A vCPU's guard pages: up to guard_pages, each with its own handler and opaque; index 0 is its
// checkpoint, and the calls named for the checkpoint are index 0's. A store to one, once
// protected, faults to that page's handler on that vCPU, given the fault address and a context
// it may change (to step over the store, say, or resume elsewhere). The runtime keeps only each
// page's address: the caller places the page (x86 right before its CPU state), so a check stays
// one store at a fixed offset from the state pointer.
// Twenty: the PowerPC JIT's five contexts' four slots each, eleven armed for good (FP and VEC off,
// and the exit context's) and nine a kick arms (time to exit, where the vCPU stopped outside native
// code; X360_PPC_JIT_DESIGN.md section 3).
// (x86-64: twenty-three, all armed for good, seven of the contexts' and their second run's sixteen, PPC::jit::word_kicks.)
constexpr unsigned guard_pages = 24;
bool set_guard_page(unsigned vcpu, unsigned index, void *page, checkpoint_handler handler, void *opaque);
bool set_checkpoint_page(unsigned vcpu, void *page, checkpoint_handler handler, void *opaque);
// vCPU 0's checkpoint page.
bool set_checkpoint_page(void *page, checkpoint_handler handler, void *opaque);
// Only a vCPU arms its own pages: from guest code (these calls), or from its timer or kick
// handler on its own thread (timer_registers::protect_guard). Another thread that wants it
// stopped writes its request, then kicks it.
bool protect_guard(unsigned index);
bool protect_checkpoint();
// The calling vCPU's own pages.
void unprotect_guard(unsigned index);
void unprotect_checkpoint();
// Above one vCPU: kick(vcpu), from any thread, stops that vCPU out of guest code; before it runs
// guest code again, on its own thread, the kick handler runs (one per process; current_vcpu()
// names the vCPU). A vCPU out of the VM when kicked (in a host service, asleep in WFI) runs it
// before it re-enters. Kicks before the handler runs are one kick. A kick does not end a WFI
// sleep: wake does. What the kicker wrote before kick, the handler sees.
using kick_handler = void (*)(void *opaque, uint64_t pc, const timer_registers &registers);
void set_kick_handler(kick_handler handler, void *opaque);
bool kick(unsigned vcpu);
// EL1_LATE_LOG: from the guest, right after a WFI: logs an entry that took long to reach guest code.
void woke();
// The calling vCPU waits until woken or its service timer's deadline, where the host has no sleep instruction for it
// (WHP: a host wait; HVF's WFI is the board's own).
void wait_for_wake();
// The calling thread's vCPU: 0 for the VM's first thread, then in the order threads first
// entered; ~0u for a thread with none. WHP and KVM: 0.
unsigned current_vcpu();
// The calling vCPU's timed sleeps (a WFI with its timer armed) may end late, by the host timer's ~20-30 us: slept
// whole, not ended 60 us early and spun to the deadline. For a thread whose deadlines are polls, not timers.
void set_lax_sleep(bool lax);
// Ends the vCPU's WFI sleep, from any thread. A wake that comes while it runs is kept and ends
// its next WFI at once; wakes before it sleeps again are one wake.
void wake(unsigned vcpu);
// Hardware watchpoints: the host CPU's own (AArch64 DBGWVRn_EL1/DBGWCRn_EL1). A data access by
// code in the VM that touches [address, address + bytes) of its virtual addresses stops before the
// access; the watch handler (one per process) runs on that vCPU's thread outside the VM, given the
// code's pc, the address the access touched and its direction; then the access runs, the
// watchpoints off for that one step, and the vCPU goes on. `bytes`: within one aligned doubleword,
// or a power of two from 8 to 2 GB at an address aligned to it. A slot set or cleared takes effect
// on each vCPU when it next enters the VM (a running vCPU's next exit). watchpoint_count() slots
// (the CPU's; 0 where the backend has none: KVM and WHP so far, whose set_watchpoint is false).
using watch_handler = void (*)(void *opaque, unsigned vcpu, uint64_t pc, uint64_t address, bool write);
unsigned watchpoint_count();
bool set_watchpoint(unsigned slot, uint64_t address, uint64_t bytes, bool read, bool write);
void clear_watchpoint(unsigned slot);
void set_watch_handler(watch_handler handler, void *opaque);
// The vCPUs that arm the watchpoints (bit n: vCPU n; all at first): a machine whose own device
// threads touch what its guest's are watched for leaves theirs out.
void set_watch_vcpus(uint64_t mask);
// In-place service: it runs with C's floating-point control, FPCR 0.
using in_place_service = void (*)(void *opaque, const fault_context &context);
void set_in_place_service(in_place_service service, void *opaque);
uint64_t guest_counter();
uint64_t guest_counter_frequency();
uint64_t host_thread_counter();
void schedule_service_timer(uint64_t compare);
void unschedule_service_timer();
bool shutdown();
void mark_process_layout();
bool restartable();
int enter(int (*fn)(void *), void *arg);
void note_progress();
// A guest that stopped where the VM cannot follow (enter returned -1 from inside its run) is left
// mid-run, holding whatever it held: libc's atexit lock, a static's guard, a stream's lock. The
// process may go on to report it, but must not leave through exit(), whose handlers can wait on
// those for ever. abandoned_reason() says why (null while no guest was left); leave() ends the
// process at once with the status, flushing stdout if no one holds it.
const char *abandoned_reason();
// Leave the guest mid-run from outside the VM, saying why (a machine whose frame cannot end, closed):
// on macOS and Windows every vCPU leaves the VM at once and each run ends with -1, as after a fault EL1
// cannot follow; on KVM only said (its runtime does not force its vCPUs out yet).
void abandon_guest(const char *reason);
[[noreturn]] void leave(int status);
// Memory that left the process (unmapped, or mapped over) leaves the VM: what EL1 owned of it is no
// longer owned, and its identity views are unmapped, so a later mapping at that address is the VM's
// only by its own rules. From any thread outside the VM; inside it the system call does this.
void forget_memory(void *address, size_t bytes);
} // namespace el1
