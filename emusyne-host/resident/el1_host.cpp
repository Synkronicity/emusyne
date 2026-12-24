#if defined(EMUSYNE_HAS_WHP)
#include "el1_host.h"
#include "el1_profile.h"
#include "helpers/host_memory/services.h"
#include "host_service_ids.h"
#include "whp_runtime.h"
#include "whp_code_memory.h"
#include "whp_heap_memory.h"
#include "x86_resident.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <vector>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <intrin.h>
namespace el1 {
bool start_profile(const std::string &, uint32_t, uint32_t) { return false; }
void stop_profile() {}
profile_status get_profile_status() { return {}; }
void poll_profile() {}
// timer_registers' vcpu here: a whp_registers (the interrupted context inside the VM, else a stopped VP's index).
namespace {
struct whp_registers {
    fault_context *context{};
    unsigned vp{};
};
}
uint64_t timer_registers::get(unsigned n) const {
    const auto *r = static_cast<const whp_registers *>(vcpu);
    if (!r || n >= 16) return 0;
    return r->context ? r->context->gpr[n] : whp::vp_register(r->vp, n);
}
void timer_registers::set(unsigned n, uint64_t value) const {
    const auto *r = static_cast<const whp_registers *>(vcpu);
    if (!r || n >= 16) return;
    if (r->context) r->context->gpr[n] = value;
    else whp::set_vp_register(r->vp, n, value);
}
namespace {
timer_handler whp_timer{};
void *whp_timer_opaque{};
}
// Each VP's own local APIC timer: its expiry an interrupt inside, where the handler runs (HVF's: a timer exit).
void set_timer_handler(timer_handler handler, void *opaque) {
    whp_timer = handler;
    whp_timer_opaque = opaque;
    whp::set_resident_timer_handler(
        handler ? +[](void *, uint64_t pc, uint64_t counter, const whp::timer_registers &interrupted) {
            whp_registers r{interrupted.context, whp::current_vp()};
            return whp_timer(whp_timer_opaque, pc, counter, timer_registers{&r});
        } : nullptr,
        nullptr);
}
bool timer_registers::protect_checkpoint() const { return false; }
bool timer_registers::protect_guard(unsigned index) const { return whp::protect_vp_guard(index); }
bool timer_registers::enter_in_place() const { return false; }
void timer_registers::timer_state(uint64_t &ctl, uint64_t &cval, uint64_t &counter, bool &masked) const {
    ctl = cval = counter = 0;
    masked = false;
}
void set_in_place_service(in_place_service, void *) {}
// No hardware watchpoints here yet (el1_host.h): set_watchpoint refuses.
unsigned watchpoint_count() { return 0; }
bool set_watchpoint(unsigned, uint64_t, uint64_t, bool, bool) { return false; }
void clear_watchpoint(unsigned) {}
void set_watch_handler(watch_handler, void *) {}
void set_watch_vcpus(uint64_t) {}
bool set_checkpoint_page(void *, checkpoint_handler, void *) { return false; }
void unprotect_checkpoint() {}
bool set_checkpoint_page(unsigned, void *, checkpoint_handler, void *) { return false; }
bool protect_checkpoint() { return false; }
bool set_guard_page(unsigned vcpu, unsigned index, void *page, checkpoint_handler handler, void *opaque) {
    // EL1_NO_GUARDS=1 (a test switch): no guard pages, as before WHP had them.
    static const bool none = std::getenv("EL1_NO_GUARDS") != nullptr;
    return !none && whp::set_vp_guard_page(vcpu, index, page, handler, opaque);
}
bool protect_guard(unsigned index) { return whp::protect_vp_guard(index); }
void unprotect_guard(unsigned index) { whp::unprotect_vp_guard(index); }
namespace {
kick_handler whp_kick{};
void *whp_kick_opaque{};
}
void set_kick_handler(kick_handler handler, void *opaque) {
    whp_kick = handler;
    whp_kick_opaque = opaque;
    whp::set_vp_kick_handler(handler ? +[](void *, uint64_t pc) {
                                 whp_registers r{nullptr, whp::current_vp()};
                                 whp_kick(whp_kick_opaque, pc, timer_registers{&r});
                             } : nullptr,
                             nullptr);
    // Inside the VM too (another VP's kick through the local APICs): the interrupted context's registers.
    whp::set_resident_kick_handler(handler ? +[](void *, uint64_t pc, uint64_t, const whp::timer_registers &interrupted) -> uint64_t {
                                       if (!whp_kick) return 0; // cleared at a teardown (the runtime keeps its copy while running)
                                       whp_registers r{interrupted.context, whp::current_vp()};
                                       whp_kick(whp_kick_opaque, pc, timer_registers{&r});
                                       return 0;
                                   } : nullptr,
                                   nullptr);
}
bool kick(unsigned vcpu) { return whp::vp_kick(vcpu); }
unsigned current_vcpu() { return whp::current_vp(); }
void vcpu_sampling(bool) {} // no per-vCPU sampler on this host
void wake(unsigned vcpu) {
    if (whp::resident_timer_ready()) whp::resident_wake_vp(vcpu);
    else whp::vp_wake(vcpu);
}
void woke() { whp::resident_woke(); }
void set_lax_sleep(bool) {}
void wait_for_wake() {
    if (whp::resident_timer_ready() && whp::resident()) whp::resident_idle_until_woken();
    else whp::vp_sleep();
}
uint64_t guest_counter() { return whp::resident() ? __rdtsc() : whp::host_counter(); }
uint64_t guest_counter_frequency() { return whp::counter_ready() ? whp::counter_hz() : 0; }
uint64_t host_thread_counter() { return whp::host_counter(); }
void schedule_service_timer(uint64_t compare) {
    if (whp::resident_timer_ready()) whp::resident_schedule_service_timer(compare);
    whp::vp_set_deadline(compare);
}
void unschedule_service_timer() {
    if (whp::resident_timer_ready()) whp::resident_unschedule_service_timer();
    whp::vp_set_deadline(0);
}

bool set_host_service(host_service id, host_service_handler h) {
    return whp::set_host_service(static_cast<unsigned>(id), {h.opaque, h.request_bytes, h.invoke});
}

int call_host_service(host_service id, void *request) { return whp::call_host_service(static_cast<unsigned>(id), request); }
unsigned stage1_va_bits() { return 47; }
const host_memory::capabilities &host_capabilities() {
    static constexpr host_memory::capabilities capabilities{
        .resident = true, .isa = host_memory::instruction_set::x86_64,
        .remap = host_memory::remap_cost::page_table_edit,
        .ordering = host_memory::memory_ordering::tso_inherent,
        .host_page_bytes = 4096, .granule_bytes = 4096, .address_bits = 47, .vcpus = 16,
        .wake = true, .exception_reflection = true, .fault_direction = true};
    return capabilities;
}
bool set_tso_memory_model(bool enabled) { return enabled; }
bool set_vcpu_count(unsigned count) { return count >= 1 && count <= 16; }
bool prepare_vcpu_thread() { return whp::prepare_vcpu_thread(); }
// el1's fault context is the runtime's own (x86-64's), so a handler's context resumes as it is.
extern "C" [[noreturn]] void el1_resume_fault_context(const fault_context *context) { whp::resume_fault_context(context); }
bool set_linear_memory_backend(const linear_memory_backend *) { return false; }
namespace {
resident_memory_backend resident_backend{};
}
// A resident fault (taken in the VM) to the backend: its syndrome is #PF's error code.
bool set_resident_memory_backend(const resident_memory_backend *backend) {
    resident_backend = backend ? *backend : resident_memory_backend{};
    if (!resident_backend.fault) return whp::set_fault_handler(nullptr, nullptr);
    return whp::set_fault_handler(&resident_backend, [](void *opaque, whp::fault_context &context) {
        const auto &b = *static_cast<const resident_memory_backend *>(opaque);
        return b.fault(b.opaque, context.address, context.error, context);
    });
}
bool add_resident_memory_backing(void *p, size_t n) { return whp::add_memory(p, n, true); }
bool add_resident_memory_window(void *p, size_t n) { return whp::unmap_memory(reinterpret_cast<uintptr_t>(p), n); }
bool map_resident_memory(uint64_t va, const void *p, size_t n, bool w) { return whp::map_memory(va, p, n, w); }
bool protect_resident_memory(uint64_t va, size_t n, bool r, bool w) { return whp::protect_memory(va, n, r, w); }
bool unmap_resident_memory(uint64_t va, size_t n) { return whp::unmap_memory(va, n); }
bool map_resident_linear_page(uint32_t, const void *, bool) { return false; }

resident_memory_stats get_resident_memory_stats() {
    const auto s = whp::get_memory_stats(); return {s.faults, s.mappings, s.table_bytes};
}

void flush_linear_memory() {}
void settle_resident_edits() {}
void invalidate_linear_memory(uint32_t) {}
bool available() { return whp::available(); }
bool shutdown() { return whp::shutdown(); }
void mark_process_layout() {}
bool restartable() { return !whp::initialized(); }

int enter(int (*fn)(void *), void *arg) {
    static uint64_t prepared{};
    if (prepared != whp::generation()) {
        if (!whp::heap_memory::register_allocations() || !whp::add_runtime_modules()) {
            std::fprintf(stderr, "[el1] the heap or the runtime's modules could not be registered with the VM\n");
            return -1;
        }
        prepared = whp::generation();
    }
    // The counter's offset for host threads measured from inside, before the payload reads the counter.
    // In the thread's TLS block, which the VM holds: a thread set up for the VM before it enters (prepare_vcpu_thread)
    // had its stack registered only as deep as it was then.
    struct payload {
        int (*fn)(void *);
        void *arg;
    };
    static thread_local payload p;
    p = {fn, arg};
    return whp::enter(+[](void *opaque) {
        const auto &q = *static_cast<payload *>(opaque);
        static const bool trace = std::getenv("WHP_TRACE_VPS") != nullptr;
        if (trace) std::fprintf(stderr, "[el1] payload starts on VP %u\n", whp::current_vp());
        whp::calibrate_counter_in_vm();
        whp::prepare_resident_vp();
        return q.fn(q.arg);
    }, &p);
}

void note_progress() { whp::note_progress(); }
const char *abandoned_reason() { return whp::abandoned_reason(); }
void abandon_guest(const char *reason) {
    std::fprintf(stderr, "[el1] the guest left as it runs (%s): not supported by this runtime, its vCPUs run on\n", reason);
}

namespace {
// The host interface's table, over WHP's own API.
namespace rt = ::whp;
constexpr const char *table_name = "whp";
// The heap arena first: el1::enter registers the allocations in it, and maps the runtime's modules
// (ucrtbase, libc++, ...) the guest's C code calls, which whp::enter alone does not.
bool prepare_runtime() { return whp::heap_memory::initialize() && rt::initialize() && rt::code_memory::initialize(); }
constexpr auto run_guest = &el1::enter;
void *reserve_address_space(size_t bytes) { return VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS); }
void release_address_space(void *at, size_t) { VirtualFree(at, 0, MEM_RELEASE); }
// The run loop's word for a fault nothing claimed (pc_whp.cpp's fault_fatal).
[[noreturn]] void unclaimed(rt::fault_context &) {
    asm volatile("outb %%al, $0xEA; ud2" ::: "memory");
    __builtin_unreachable();
}
[[noreturn]] void resume(rt::fault_context &saved) { rt::resume_fault_context(&saved); }
#include "x86_host_table.inc"
} // namespace

const host_memory::host &host_table() { return table; }
} // namespace el1

#elif defined(EMUSYNE_HAS_KVM)
#include "el1_host.h"
#include "el1_profile.h"
#include "helpers/host_memory/services.h"
#include "host_service_ids.h"
#include "kvm_runtime.h"
#include "kvm_code_memory.h"
#include "x86_resident.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <vector>
#include <sys/mman.h>
namespace el1 {
bool start_profile(const std::string &, uint32_t, uint32_t) { return false; }
void stop_profile() {}
profile_status get_profile_status() { return {}; }
void poll_profile() {}
// timer_registers' vcpu here: a kvm_registers (the interrupted context inside the VM, else a stopped VP's index).
namespace {
struct kvm_registers {
    fault_context *context{};
    unsigned vp{};
};
}
uint64_t timer_registers::get(unsigned n) const {
    const auto *r = static_cast<const kvm_registers *>(vcpu);
    if (!r || n >= 16) return 0;
    return r->context ? r->context->gpr[n] : kvm::vp_register(r->vp, n);
}
void timer_registers::set(unsigned n, uint64_t value) const {
    const auto *r = static_cast<const kvm_registers *>(vcpu);
    if (!r || n >= 16) return;
    if (r->context) r->context->gpr[n] = value;
    else kvm::set_vp_register(r->vp, n, value);
}
namespace {
timer_handler kvm_timer{};
void *kvm_timer_opaque{};
}
// Each VP's own local APIC timer: its expiry an interrupt inside, where the handler runs (HVF's: a timer exit).
void set_timer_handler(timer_handler handler, void *opaque) {
    kvm_timer = handler;
    kvm_timer_opaque = opaque;
    kvm::set_resident_timer_handler(
        handler ? +[](void *, uint64_t pc, uint64_t counter, const kvm::timer_registers &interrupted) {
            kvm_registers r{interrupted.context, kvm::current_vp()};
            return kvm_timer(kvm_timer_opaque, pc, counter, timer_registers{&r});
        } : nullptr,
        nullptr);
}
bool timer_registers::protect_checkpoint() const { return false; }
bool timer_registers::protect_guard(unsigned index) const { return kvm::protect_vp_guard(index); }
bool timer_registers::enter_in_place() const { return false; }
void timer_registers::timer_state(uint64_t &ctl, uint64_t &cval, uint64_t &counter, bool &masked) const {
    ctl = cval = counter = 0;
    masked = false;
}
void set_in_place_service(in_place_service, void *) {}
// No hardware watchpoints here yet (el1_host.h): set_watchpoint refuses.
unsigned watchpoint_count() { return 0; }
bool set_watchpoint(unsigned, uint64_t, uint64_t, bool, bool) { return false; }
void clear_watchpoint(unsigned) {}
void set_watch_handler(watch_handler, void *) {}
void set_watch_vcpus(uint64_t) {}
bool set_checkpoint_page(void *, checkpoint_handler, void *) { return false; }
void unprotect_checkpoint() {}
bool set_checkpoint_page(unsigned, void *, checkpoint_handler, void *) { return false; }
bool protect_checkpoint() { return false; }
bool set_guard_page(unsigned vcpu, unsigned index, void *page, checkpoint_handler handler, void *opaque) {
    // EL1_NO_GUARDS=1 (a test switch): no guard pages.
    static const bool none = std::getenv("EL1_NO_GUARDS") != nullptr;
    if (none || vcpu >= kvm::max_vps || index >= kvm::vp_guard_count) return false;
    // The runtime's context is this interface's with more after it: the handler takes the part it knows.
    struct owner {
        checkpoint_handler handler{};
        void *opaque{};
    };
    static std::array<std::array<owner, kvm::vp_guard_count>, kvm::max_vps> owners{};
    owner &mine = owners[vcpu][index] = {handler, opaque};
    return kvm::set_vp_guard_page(vcpu, index, page, handler ? +[](void *o, uint64_t address, kvm::fault_context &context) {
                                      const auto &to = *static_cast<const owner *>(o);
                                      return to.handler(to.opaque, address, context);
                                  } : nullptr, &mine);
}
bool protect_guard(unsigned index) { return kvm::protect_vp_guard(index); }
void unprotect_guard(unsigned index) { kvm::unprotect_vp_guard(index); }
namespace {
kick_handler kvm_kick{};
void *kvm_kick_opaque{};
}
void set_kick_handler(kick_handler handler, void *opaque) {
    kvm_kick = handler;
    kvm_kick_opaque = opaque;
    kvm::set_vp_kick_handler(handler ? +[](void *, uint64_t pc) {
                                 kvm_registers r{nullptr, kvm::current_vp()};
                                 kvm_kick(kvm_kick_opaque, pc, timer_registers{&r});
                             } : nullptr,
                             nullptr);
    // Inside the VM too (another VP's kick through the local APICs): the interrupted context's registers.
    kvm::set_resident_kick_handler(handler ? +[](void *, uint64_t pc, uint64_t, const kvm::timer_registers &interrupted) -> uint64_t {
                                       if (!kvm_kick) return 0; // cleared at a teardown (the runtime keeps its copy while running)
                                       kvm_registers r{interrupted.context, kvm::current_vp()};
                                       kvm_kick(kvm_kick_opaque, pc, timer_registers{&r});
                                       return 0;
                                   } : nullptr,
                                   nullptr);
}
bool kick(unsigned vcpu) { return kvm::vp_kick(vcpu); }
unsigned current_vcpu() { return kvm::current_vp(); }
void vcpu_sampling(bool) {} // no per-vCPU sampler on this host
void wake(unsigned vcpu) {
    if (kvm::resident_timer_ready()) kvm::resident_wake_vp(vcpu);
    else kvm::vp_wake(vcpu);
}
void woke() { kvm::resident_woke(); }
void set_lax_sleep(bool) {}
void wait_for_wake() {
    if (kvm::resident_timer_ready() && kvm::resident()) kvm::resident_idle_until_woken();
    else kvm::vp_sleep();
}
uint64_t guest_counter() { return kvm::resident() ? __builtin_ia32_rdtsc() : kvm::host_counter(); }
uint64_t guest_counter_frequency() { return kvm::counter_ready() ? kvm::counter_hz() : 0; }
uint64_t host_thread_counter() { return kvm::host_counter(); }
void schedule_service_timer(uint64_t compare) {
    if (kvm::resident_timer_ready()) kvm::resident_schedule_service_timer(compare);
    kvm::vp_set_deadline(compare);
}
void unschedule_service_timer() {
    if (kvm::resident_timer_ready()) kvm::resident_unschedule_service_timer();
    kvm::vp_set_deadline(0);
}

bool set_host_service(host_service id, host_service_handler h) {
    return kvm::set_host_service(static_cast<unsigned>(id), {h.opaque, h.request_bytes, h.invoke});
}

int call_host_service(host_service id, void *request) { return kvm::call_host_service(static_cast<unsigned>(id), request); }
unsigned stage1_va_bits() { return 47; }
const host_memory::capabilities &host_capabilities() {
    static constexpr host_memory::capabilities capabilities{
        .resident = true, .isa = host_memory::instruction_set::x86_64,
        .remap = host_memory::remap_cost::page_table_edit,
        .ordering = host_memory::memory_ordering::tso_inherent,
        .host_page_bytes = 4096, .granule_bytes = 4096, .address_bits = 47, .vcpus = kvm::max_vps,
        .process_mapping = true, .wake = true, .dirty_log = true, .exception_reflection = true,
        .fault_direction = true};
    return capabilities;
}
bool set_tso_memory_model(bool enabled) { return enabled; } // x86 is TSO
bool set_vcpu_count(unsigned count) { return count >= 1 && count <= kvm::max_vps; }
bool prepare_vcpu_thread() { return kvm::prepare_vcpu_thread(); }
// el1's fault context is the runtime's own (x86-64's), so a handler's context resumes as it is.
extern "C" [[noreturn]] void el1_resume_fault_context(const fault_context *context) { kvm::resume_fault_context(static_cast<const kvm::fault_context *>(context)); }
bool set_linear_memory_backend(const linear_memory_backend *) { return false; }
namespace {
resident_memory_backend resident_backend{};
}
// A resident fault (taken in the VM) to the backend: its syndrome is #PF's error code.
bool set_resident_memory_backend(const resident_memory_backend *backend) {
    resident_backend = backend ? *backend : resident_memory_backend{};
    if (!resident_backend.fault) return kvm::set_fault_handler(nullptr, nullptr);
    return kvm::set_fault_handler(&resident_backend, [](void *opaque, kvm::fault_context &context) {
        const auto &b = *static_cast<const resident_memory_backend *>(opaque);
        return b.fault(b.opaque, context.address, context.error, context);
    });
}
bool add_resident_memory_backing(void *p, size_t n) { return kvm::add_memory(p, n, true); }
bool add_resident_memory_window(void *p, size_t n) { return kvm::unmap_memory(reinterpret_cast<uintptr_t>(p), n); }
bool map_resident_memory(uint64_t va, const void *p, size_t n, bool w) { return kvm::map_memory(va, p, n, w); }
bool protect_resident_memory(uint64_t va, size_t n, bool r, bool w) { return kvm::protect_memory(va, n, r, w); }
bool unmap_resident_memory(uint64_t va, size_t n) { return kvm::unmap_memory(va, n); }
bool map_resident_linear_page(uint32_t, const void *, bool) { return false; }

resident_memory_stats get_resident_memory_stats() {
    const auto s = kvm::get_memory_stats(); return {s.faults, s.mappings, s.table_bytes};
}

void flush_linear_memory() {}
void settle_resident_edits() {}
void invalidate_linear_memory(uint32_t) {}
bool available() { return kvm::available(); }
bool shutdown() { return kvm::shutdown(); }
void mark_process_layout() {}
bool restartable() { return !kvm::initialized(); }
int enter(int (*fn)(void *), void *arg) {
    // The counter's offset for host threads measured from inside, before the payload reads the counter; as on WHP.
    struct payload {
        int (*fn)(void *);
        void *arg;
    };
    static thread_local payload p;
    p = {fn, arg};
    return kvm::enter(+[](void *opaque) {
        const auto &q = *static_cast<payload *>(opaque);
        kvm::calibrate_counter_in_vm();
        kvm::prepare_resident_vp();
        return q.fn(q.arg);
    }, &p);
}
void note_progress() { kvm::note_progress(); }
const char *abandoned_reason() { return kvm::abandoned_reason(); }
void abandon_guest(const char *reason) {
    std::fprintf(stderr, "[el1] the guest left as it runs (%s): not supported by this runtime, its vCPUs run on\n", reason);
}

namespace {
// The host interface's table, over KVM's own API.
namespace rt = ::kvm;
constexpr const char *table_name = "kvm";
bool prepare_runtime() { return rt::initialize() && rt::code_memory::initialize(); }
constexpr auto run_guest = &rt::enter;
void *reserve_address_space(size_t bytes) {
    void *at = mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return at == MAP_FAILED ? nullptr : at;
}
void release_address_space(void *at, size_t bytes) { munmap(at, bytes); }
// The run loop's word for a fault nothing claimed, on the saved context's stack (pc_kvm.cpp's
// fault_fatal): its reason names the address.
[[noreturn]] void unclaimed(rt::fault_context &saved) {
    asm volatile("mov %0, %%rsp; out %%al, $0xEB; ud2" ::"r"(static_cast<host_memory::x86_64_fault_context *>(&saved))
                 : "memory");
    __builtin_unreachable();
}
[[noreturn]] void resume(rt::fault_context &saved) { rt::resume_fault_context(&saved); }
#include "x86_host_table.inc"
} // namespace

const host_memory::host &host_table() { return table; }
} // namespace el1

#else
#include "el1_host.h"
#include "el1_profile.h"
#include "helpers/host_memory/process_capabilities.h"
#include "helpers/host_memory/process_host.h"
#include <cstdio>
#include <cstdlib>
#if !defined(_WIN32)
#include <unistd.h>
#endif
namespace el1 {
bool start_profile(const std::string &, uint32_t, uint32_t) { return false; }
void stop_profile() {}
profile_status get_profile_status() { return {}; }
void poll_profile() {}
uint64_t timer_registers::get(unsigned) const { return 0; }
void timer_registers::set(unsigned, uint64_t) const {}
void set_timer_handler(timer_handler, void *) {}
bool timer_registers::protect_checkpoint() const { return false; }
bool timer_registers::protect_guard(unsigned) const { return false; }
bool timer_registers::enter_in_place() const { return false; }
void timer_registers::timer_state(uint64_t &ctl, uint64_t &cval, uint64_t &counter, bool &masked) const {
    ctl = cval = counter = 0;
    masked = false;
}
void set_in_place_service(in_place_service, void *) {}
// No hardware watchpoints here yet (el1_host.h): set_watchpoint refuses.
unsigned watchpoint_count() { return 0; }
bool set_watchpoint(unsigned, uint64_t, uint64_t, bool, bool) { return false; }
void clear_watchpoint(unsigned) {}
void set_watch_handler(watch_handler, void *) {}
void set_watch_vcpus(uint64_t) {}
bool set_checkpoint_page(void *, checkpoint_handler, void *) { return false; }
void unprotect_checkpoint() {}
bool set_checkpoint_page(unsigned, void *, checkpoint_handler, void *) { return false; }
bool protect_checkpoint() { return false; }
bool set_guard_page(unsigned, unsigned, void *, checkpoint_handler, void *) { return false; }
bool protect_guard(unsigned) { return false; }
void unprotect_guard(unsigned) {}
void set_kick_handler(kick_handler, void *) {}
bool kick(unsigned) { return false; }
unsigned current_vcpu() { return 0; }
void vcpu_sampling(bool) {} // no per-vCPU sampler on this host
void wake(unsigned) {}
void woke() {}
void set_lax_sleep(bool) {}
void wait_for_wake() {}
uint64_t guest_counter() { return 0; }
uint64_t guest_counter_frequency() { return 0; }
uint64_t host_thread_counter() { return 0; }
void schedule_service_timer(uint64_t) {}
void unschedule_service_timer() {}
bool set_host_service(host_service, host_service_handler) { return false; }
int call_host_service(host_service, void *) { return -1; }
unsigned stage1_va_bits() { return 0; }
const host_memory::capabilities &host_capabilities() { return host_memory::process_capabilities(); }
// The process host's table (the layer's): no VM here.
const host_memory::host &host_table() { return host_memory::process_host(); }
bool set_tso_memory_model(bool) { return false; }
bool set_vcpu_count(unsigned count) { return count == 1; }
bool prepare_vcpu_thread() { return true; }
extern "C" [[noreturn]] void el1_resume_fault_context(const fault_context *) { std::abort(); }
bool set_linear_memory_backend(const linear_memory_backend *) { return false; }
bool set_resident_memory_backend(const resident_memory_backend *) { return false; }
bool add_resident_memory_backing(void *, size_t) { return false; }
bool add_resident_memory_window(void *, size_t) { return false; }
bool map_resident_memory(uint64_t, const void *, size_t, bool) { return false; }
bool protect_resident_memory(uint64_t, size_t, bool, bool) { return false; }
bool unmap_resident_memory(uint64_t, size_t) { return false; }
bool map_resident_linear_page(uint32_t, const void *, bool) { return false; }
resident_memory_stats get_resident_memory_stats() { return {}; }
void flush_linear_memory() {}
void settle_resident_edits() {}
void invalidate_linear_memory(uint32_t) {}
bool available() { return false; }
bool shutdown() { return true; }
void mark_process_layout() {}
bool restartable() { return false; }
int enter(int (*)(void *), void *) { return -1; }
void note_progress() {}
const char *abandoned_reason() { return nullptr; }
void abandon_guest(const char *reason) {
    std::fprintf(stderr, "[el1] the guest left as it runs (%s): not supported by this runtime, its vCPUs run on\n", reason);
}
} // namespace el1
#endif

#include <cstdio>
#include <cstdlib>
namespace el1 {
[[noreturn]] void leave(int status) {
    std::fflush(stdout);
    std::_Exit(status);
}
void forget_memory(void *, size_t) {}
} // namespace el1
