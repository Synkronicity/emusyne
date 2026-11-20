#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace kvm {
// x86 encoding order.
enum gpr_index : size_t { rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi, r8, r9, r10, r11, r12, r13, r14, r15 };
struct alignas(16) fault_context {
    static constexpr uint64_t divide_error = ~uint64_t{0};
    static constexpr uint64_t general_protection = ~uint64_t{1};
    static constexpr uint64_t debug_trap = ~uint64_t{2};
    static constexpr uint64_t timer_interrupt = ~uint64_t{3};
    static constexpr uint64_t wake_interrupt = ~uint64_t{4};
    static constexpr uint64_t x87_error = ~uint64_t{5};
    static constexpr uint64_t simd_error = ~uint64_t{6};
    static constexpr uint64_t device_not_available = ~uint64_t{7};
    std::array<uint64_t, 16> gpr{};
    uint64_t pc{}, flags{}, error{}, address{};
    alignas(16) std::array<unsigned char, 512> fxsave{};
    std::array<unsigned char, 256> ymm_high{};
    // CR0's low byte at fxsave[464], which FXSAVE and FXRSTOR leave alone.
    void resume_ts(bool on) { fxsave[464] = on ? 8 : 0; }
    // C's floating-point environment.
    void use_c_floating_point() {
        const uint16_t cw = 0x037F;
        const uint32_t mxcsr = 0x1F80;
        std::memcpy(fxsave.data(), &cw, sizeof cw);
        std::memset(fxsave.data() + 2, 0, 4);
        std::memcpy(fxsave.data() + 24, &mxcsr, sizeof mxcsr);
    }
};
static_assert(sizeof(fault_context) == 928);
static_assert(offsetof(fault_context, fxsave) == 160);
// SysV keeps 128 bytes below RSP: the red zone.
constexpr uint64_t red_zone_bytes = 128;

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
};
using timer_handler = uint64_t (*)(void *opaque, uint64_t pc, uint64_t counter,
                                   const timer_registers &registers);
bool set_timer_handler(timer_handler handler, void *opaque);
using checkpoint_handler = bool (*)(void *opaque, uint64_t address, fault_context &context);
bool set_checkpoint_page(void *page, checkpoint_handler handler, void *opaque);
void unprotect_checkpoint();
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
