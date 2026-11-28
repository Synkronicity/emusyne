#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace whp {
// x86 encoding order.
enum gpr_index : size_t { rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi, r8, r9, r10, r11, r12, r13, r14, r15 };
struct alignas(16) fault_context {
    // #DE has no architectural error code. Page-fault error words cannot use this value.
    static constexpr uint64_t divide_error = ~uint64_t{0};
    static constexpr uint64_t general_protection = ~uint64_t{1};
    static constexpr uint64_t debug_trap = ~uint64_t{2};
    static constexpr uint64_t timer_interrupt = ~uint64_t{3};
    static constexpr uint64_t wake_interrupt = ~uint64_t{4};
    // #MF (x87) and #XM (SIMD): no error code.
    static constexpr uint64_t x87_error = ~uint64_t{5};
    static constexpr uint64_t simd_error = ~uint64_t{6};
    static constexpr uint64_t device_not_available = ~uint64_t{7};
    static constexpr uint64_t fpu_guard = ~uint64_t{8};
    std::array<uint64_t, 16> gpr{};
    uint64_t pc{}, flags{}, error{}, address{};
    alignas(16) std::array<unsigned char, 512> fxsave{};
    std::array<unsigned char, 256> ymm_high{};
    // CR0's low byte at fxsave[464], which FXSAVE and FXRSTOR leave alone.
    void resume_ts(bool on) { fxsave[464] = on ? 8 : 0; }
    void use_c_floating_point() {
        const uint16_t cw = 0x037F; // FNINIT's
        const uint32_t mxcsr = 0x1F80;
        std::memcpy(fxsave.data(), &cw, sizeof cw);
        std::memset(fxsave.data() + 2, 0, 4); // FSW, and an empty stack's abridged tag word
        std::memcpy(fxsave.data() + 24, &mxcsr, sizeof mxcsr);
    }
};
static_assert(sizeof(fault_context) == 928);
static_assert(offsetof(fault_context, fxsave) == 160);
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
// Memory reserved whole: a page committed after the mapping is the VM's as well, and one never
// committed stops the VM with a memory-access exit.
bool add_lazy_region(void *address, size_t bytes, bool executable);
uint32_t commit_memory(void *address, size_t bytes);
// Decommits the whole commit chunks inside the range; only with no partition. Returns the bytes decommitted.
size_t release_memory(void *address, size_t bytes);
uint32_t commit_host_memory(void *address, size_t bytes);
bool resident();
bool set_environment(const char *name, const char *value);
// CR4.FSGSBASE is on in the VP: code may WRFSBASE.
bool fsgsbase();
// The shared user and hypervisor pages: 0x7FFE0000, 0x7FFE8000.
bool claim_low_va();
// The host's shared pages: 0x7FFE0000, 0x7FFE8000.
bool set_shared_pages_out(bool out);
int enter(int (*fn)(void *), void *arg);
void note_progress();
uint64_t entry_count();
bool shutdown();
uint64_t generation();
bool initialized();
struct memory_stats { uint64_t faults{}, mappings{}, table_bytes{}, service_flushes{}; };
memory_stats get_memory_stats();
bool add_runtime_modules();
extern "C" [[noreturn]] void whp_resume_fault_context(const fault_context *);

// RDTSC does not exit; WHvCancelRunVirtualProcessor stops the VP.
struct timer_registers {
    fault_context *context{};
    uint64_t get(unsigned n) const;
    void set(unsigned n, uint64_t value) const;
    bool protect_checkpoint() const;
};
using timer_handler = uint64_t (*)(void *opaque, uint64_t pc, uint64_t counter,
                                   const timer_registers &registers);
bool set_timer_handler(timer_handler handler, void *opaque);
using checkpoint_handler = bool (*)(void *opaque, uint64_t address, fault_context &context);
bool set_checkpoint_page(void *page, checkpoint_handler handler, void *opaque);
void unprotect_checkpoint();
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

// The VM's own local APIC, emulated by the hypervisor: a wait halts the VP inside the hypervisor
// until the timer fires. One-shots fire no sooner than ~100 us, the hypervisor's floor.
bool set_resident_timer_handler(timer_handler handler, void *opaque);
void resident_schedule_service_timer(uint64_t compare);
void resident_unschedule_service_timer();
void resident_wait_until(uint64_t counter);
void resident_halt_until_event(uint64_t counter, const volatile bool *woken);
struct resident_timer_stats { uint64_t interrupts{}, arms{}, waits{}, halts{}, refused_checkpoints{},
                                       checkpoint_arms{}, checkpoint_hits{}, naps{}, same_arms{},
                                       wakes{}, wakes_requested{}; };
bool resident_nap(uint64_t ticks);
bool set_resident_wake_handler(timer_handler handler, void *opaque);
void request_resident_wake();
resident_timer_stats get_resident_timer_stats();
}
