#if defined(EMUSYNE_HAS_WHP)
#include "el1_host.h"
#include "el1_profile.h"
#include "helpers/host_memory/services.h"
#include "whp_runtime.h"
#include "whp_heap_memory.h"
#include <cstdlib>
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
void set_in_place_service(in_place_service, void *) {}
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
void wake(unsigned) {}
uint64_t guest_counter() { return 0; }
uint64_t guest_counter_frequency() { return 0; }
uint64_t host_thread_counter() { return 0; }
void schedule_service_timer(uint64_t) {}
void unschedule_service_timer() {}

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
        .host_page_bytes = 4096, .granule_bytes = 4096, .address_bits = 47, .vcpus = 1,
        .wake = true, .exception_reflection = true};
    return capabilities;
}
bool set_tso_memory_model(bool enabled) { return enabled; }
bool set_vcpu_count(unsigned count) { return count == 1; }
extern "C" [[noreturn]] void el1_resume_fault_context(const fault_context *) { std::abort(); }
bool set_linear_memory_backend(const linear_memory_backend *) { return false; }
bool set_resident_memory_backend(const resident_memory_backend *) { return false; }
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
void invalidate_linear_memory(uint32_t) {}
bool available() { return whp::available(); }
bool shutdown() { return whp::shutdown(); }
void mark_process_layout() {}
bool restartable() { return !whp::initialized(); }

int enter(int (*fn)(void *), void *arg) {
    static uint64_t prepared{};
    if (prepared != whp::generation()) {
        if (!whp::heap_memory::register_allocations() || !whp::add_runtime_modules()) return -1;
        prepared = whp::generation();
    }
    return whp::enter(fn, arg);
}

void note_progress() { whp::note_progress(); }
const char *abandoned_reason() { return whp::abandoned_reason(); }
} // namespace el1

#elif defined(EMUSYNE_HAS_KVM)
#include "el1_host.h"
#include "el1_profile.h"
#include "helpers/host_memory/services.h"
#include "kvm_runtime.h"
#include <cstdlib>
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
void set_in_place_service(in_place_service, void *) {}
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
void wake(unsigned) {}
uint64_t guest_counter() { return 0; }
uint64_t guest_counter_frequency() { return 0; }
uint64_t host_thread_counter() { return 0; }
void schedule_service_timer(uint64_t) {}
void unschedule_service_timer() {}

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
        .host_page_bytes = 4096, .granule_bytes = 4096, .address_bits = 47, .vcpus = 1,
        .process_mapping = true, .wake = true, .dirty_log = true, .exception_reflection = true};
    return capabilities;
}
bool set_tso_memory_model(bool enabled) { return enabled; } // x86 is TSO
bool set_vcpu_count(unsigned count) { return count == 1; }
extern "C" [[noreturn]] void el1_resume_fault_context(const fault_context *) { std::abort(); }
bool set_linear_memory_backend(const linear_memory_backend *) { return false; }
bool set_resident_memory_backend(const resident_memory_backend *) { return false; }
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
void invalidate_linear_memory(uint32_t) {}
bool available() { return kvm::available(); }
bool shutdown() { return kvm::shutdown(); }
void mark_process_layout() {}
bool restartable() { return !kvm::initialized(); }
int enter(int (*fn)(void *), void *arg) { return kvm::enter(fn, arg); }
void note_progress() {}
const char *abandoned_reason() { return kvm::abandoned_reason(); }
} // namespace el1

#else
#include "el1_host.h"
#include "el1_profile.h"
#include "helpers/host_memory/services.h"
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
void set_in_place_service(in_place_service, void *) {}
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
void wake(unsigned) {}
uint64_t guest_counter() { return 0; }
uint64_t guest_counter_frequency() { return 0; }
uint64_t host_thread_counter() { return 0; }
void schedule_service_timer(uint64_t) {}
void unschedule_service_timer() {}
bool set_host_service(host_service, host_service_handler) { return false; }
int call_host_service(host_service, void *) { return -1; }
unsigned stage1_va_bits() { return 0; }
const host_memory::capabilities &host_capabilities() {
#if defined(_WIN32)
    constexpr uint32_t page = 4096;
#else
    const auto page = static_cast<uint32_t>(sysconf(_SC_PAGESIZE));
#endif
    static const host_memory::capabilities capabilities{
#if defined(__aarch64__)
        .isa = host_memory::instruction_set::aarch64,
        .remap = host_memory::remap_cost::system_call,
        .ordering = host_memory::memory_ordering::absent,
#else
        .isa = host_memory::instruction_set::x86_64,
        .remap = host_memory::remap_cost::system_call,
        .ordering = host_memory::memory_ordering::tso_inherent,
#endif
        .host_page_bytes = page, .granule_bytes = page, .vcpus = 1,
#if defined(_WIN32)
        .process_mapping = false,
#else
        .process_mapping = true,
#endif
#if (defined(__linux__) || defined(__ANDROID__)) && defined(__aarch64__)
        .wake = true,
#endif
    };
    return capabilities;
}
bool set_tso_memory_model(bool) { return false; }
bool set_vcpu_count(unsigned count) { return count == 1; }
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
void invalidate_linear_memory(uint32_t) {}
bool available() { return false; }
bool shutdown() { return true; }
void mark_process_layout() {}
bool restartable() { return false; }
int enter(int (*)(void *), void *) { return -1; }
void note_progress() {}
const char *abandoned_reason() { return nullptr; }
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
