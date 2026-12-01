// enter(): the vCPU binds to the thread it is called from.
#pragma once

#include <cstdint>
#include <array>
#include <cstddef>
#include "fault_contexts.h"
#include "host_service_ids.h"

namespace host_memory { struct capabilities; }

namespace el1 {
const host_memory::capabilities &host_capabilities();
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
int call_host_service(host_service service, void *request);
unsigned stage1_va_bits();
// ACTLR_EL1.EnTSO bit
bool set_tso_memory_model(bool enabled);
// Before the VM exists: how many threads will enter it, each on its own vCPU. One by default.
bool set_vcpu_count(unsigned count);

using fault_context = host_memory::aarch64_fault_context;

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
    context.gpr[0] = reinterpret_cast<uint64_t>(argument);
    context.pc = reinterpret_cast<uint64_t>(fn);
    context.sp -= 128;
}
// Both ends must be host-page aligned. Stage 2 maps whole host pages.
bool add_resident_memory_backing(void *host, size_t bytes);
bool add_resident_memory_window(void *address, size_t bytes);
bool map_resident_memory(uint64_t address, const void *backing, size_t bytes, bool writable);
bool protect_resident_memory(uint64_t address, size_t bytes, bool readable, bool writable);
bool unmap_resident_memory(uint64_t address, size_t bytes);
bool map_resident_linear_page(uint32_t linear_page, const void *backing_page,
                              bool writable);
struct resident_memory_stats {
    uint64_t faults{}, mappings{}, table_bytes{};
};
resident_memory_stats get_resident_memory_stats();
void flush_linear_memory();
void invalidate_linear_memory(uint32_t linear);
bool available();

// Real-time service timer: the EL1 virtual timer, CNTV_*; expiry stops the vCPU.
struct timer_registers {
    void *vcpu{};
    uint64_t get(unsigned n) const;
    void set(unsigned n, uint64_t value) const;
    bool protect_checkpoint() const;
    bool enter_in_place() const;
};
using timer_handler = uint64_t (*)(void *opaque, uint64_t pc, uint64_t counter,
                                   const timer_registers &registers);
void set_timer_handler(timer_handler handler, void *opaque);
using checkpoint_handler = bool (*)(void *opaque, uint64_t address, fault_context &context);
bool set_checkpoint_page(void *page, checkpoint_handler handler, void *opaque);
void unprotect_checkpoint();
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
} // namespace el1
