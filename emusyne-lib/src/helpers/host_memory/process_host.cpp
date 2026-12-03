#include "process_host.h"
#include "mapping.h"
#include "process_capabilities.h"
#include "process_faults.h"
#include <array>

namespace host_memory {
namespace {
bool prepare() { return true; }

int run(int (*fn)(void *), void *arg) { return fn(arg); }

const char *abandoned_reason() { return nullptr; }

void *reserve(size_t bytes) {
    void *at = mapping_service{}.map(nullptr, bytes, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    return at == MAP_FAILED ? nullptr : at;
}

#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
bool set_fault_handler(void *address, size_t bytes, fault_handler handler, void *opaque) {
    return process_faults::add(address, bytes, handler, opaque);
}

// The checkpoint: its page read-only while armed, its fault the handler's.
struct checkpoint_state {
    void *page{};
    fault_handler handler{};
    void *opaque{};
} checkpoint;

fault_result checkpoint_fault(void *, uint64_t address, fault_access access, host_fault_context &context) {
    return checkpoint.handler(checkpoint.opaque, address, access, context);
}

bool set_checkpoint(void *page, fault_handler handler, void *opaque) {
    if (checkpoint.page) process_faults::remove(checkpoint.page);
    checkpoint = {page, handler, opaque};
    return !page || process_faults::add(page, process_capabilities().host_page_bytes, &checkpoint_fault, nullptr);
}

bool arm_checkpoint() {
    return checkpoint.page &&
           mapping_service{}.protect(checkpoint.page, process_capabilities().host_page_bytes, PROT_READ) == 0;
}

void disarm_checkpoint() {
    if (checkpoint.page)
        mapping_service{}.protect(checkpoint.page, process_capabilities().host_page_bytes, PROT_READ | PROT_WRITE);
}
#endif

// Host services: called in place.
struct service { int (*handler)(void *, void *){}; void *opaque{}; };
std::array<service, 4> services;

bool set_service(unsigned id, size_t request_bytes, int (*handler)(void *, void *), void *opaque) {
    if (id >= services.size() || !request_bytes || !handler || services[id].handler) return false;
    services[id] = {handler, opaque};
    return true;
}

int call_service(unsigned id, void *request) {
    return id < services.size() && services[id].handler ? services[id].handler(services[id].opaque, request) : -1;
}

const host table{
    .name = "process",
    .capabilities = &process_capabilities,
    .prepare = &prepare,
    .run = &run,
    .abandoned_reason = &abandoned_reason,
    .reserve = &reserve,
    .mapping = nullptr,
#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
    .set_fault_handler = &set_fault_handler,
    .set_checkpoint = &set_checkpoint,
    .arm_checkpoint = &arm_checkpoint,
    .disarm_checkpoint = &disarm_checkpoint,
#endif
    .set_service = &set_service,
    .call_service = &call_service,
    .code_memory = &process_code_memory,
};
} // namespace

const host &process_host() { return table; }
} // namespace host_memory
