// HVF's table of the host interface (services.h's host), over the el1 API.
#if defined(__APPLE__) && defined(__aarch64__)
#include "el1_host.h"
#include "el1_code_memory.h"
#include "el1_heap_memory.h"
#include "el1_identity_memory.h"
#include "resident_verbs.h"
#include "x86_resident.h"
#include "helpers/host_memory/services.h"
#include <array>
#include <cstdio>
#include <span>
#include <vector>
#include <sys/mman.h>

namespace el1 {
namespace {
bool prepare() {
    static bool ready = false;
    if (!ready) ready = identity_memory::capture_startup() && heap_memory::initialize() && code_memory::initialize();
    return ready;
}

void *reserve(size_t bytes) {
    void *at = ::mmap(nullptr, bytes, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (at == MAP_FAILED) return nullptr;
    if (add_resident_memory_window(at, bytes)) return at;
    ::munmap(at, bytes);
    return nullptr;
}

// The resident mapping backend's state: the backings, and an alias pool nothing here asks for. A
// backing registered again over the same file's range replaces the old (a machine started again: its
// file may reuse the descriptor).
struct mappings_state {
    std::vector<x86_resident::file_span> files;
    bool add_file(const x86_resident::file_span &f) {
        std::erase_if(files, [&](const x86_resident::file_span &old) {
            return old.fd == f.fd && old.offset < f.offset + f.bytes && f.offset < old.offset + old.bytes;
        });
        files.push_back(f);
        return true;
    }
    std::span<const x86_resident::file_span> file_list() const { return files; }
    uint8_t *alias_pool{};
    std::array<x86_resident::alias_span, x86_resident::alias_capacity> aliases{};
    size_t aliases_used{};
    std::array<uint16_t, x86_resident::alias_capacity> free_slots{};
    size_t free_count{};
} mappings_held;

struct verbs : resident_verbs {
    static constexpr const char *tag = "[el1-host]";
    static void *reserve(size_t) { return MAP_FAILED; }
};
using mapper = x86_resident::mappings<verbs, mappings_state>;

host_memory::mapping_backend mapping() {
    return {&mappings_held, &mapper::backing, &mapper::window, &mapper::map, &mapper::protect, &mapper::unmap, nullptr};
}

// Faults: one resident backend, the ranges' handlers called from a continuation in C. A fault its
// handler disowns is let run again, and the second time it is not the backend's: the VM's own
// unowned-memory path ends the run and names it.
struct fault_range {
    uint64_t begin{}, end{};
    host_memory::fault_handler handler{};
    void *opaque{};
};
struct fault_state {
    std::array<fault_range, 8> ranges{};
    size_t count{};
    bool installed{};
    fault_context pending{};
    uint64_t pending_address{}, pending_syndrome{};
    const fault_range *pending_range{};
    uint64_t disowned{~uint64_t{0}};
} faults;

[[noreturn]] void fault_continuation(fault_state *s) {
    fault_context saved = s->pending;
    // A data abort's syndrome: WnR (bit 6), a write.
    const auto access = (s->pending_syndrome >> 6) & 1 ? host_memory::fault_access::write
                                                       : host_memory::fault_access::read;
    if (s->pending_range->handler(s->pending_range->opaque, s->pending_address, access, saved) ==
        host_memory::fault_result::not_ours) {
        s->disowned = s->pending_address;
        saved = s->pending;
    }
    el1_resume_fault_context(&saved);
}

bool on_fault(void *opaque, uint64_t address, uint64_t syndrome, fault_context &context) {
    auto &s = *static_cast<fault_state *>(opaque);
    if (address == s.disowned) {
        s.disowned = ~uint64_t{0};
        return false;
    }
    for (size_t n = 0; n < s.count; n++)
        if (address >= s.ranges[n].begin && address < s.ranges[n].end) {
            s.pending = context;
            s.pending_address = address;
            s.pending_syndrome = syndrome;
            s.pending_range = &s.ranges[n];
            resume_in_c(context, &s, &fault_continuation);
            return true;
        }
    return false;
}

// A range set again (a machine started again) replaces its old self.
bool set_fault_handler(void *address, size_t bytes, host_memory::fault_handler handler, void *opaque) {
    if (!handler || !bytes) return false;
    if (!faults.installed) {
        const resident_memory_backend memory{&faults, &on_fault};
        if (!set_resident_memory_backend(&memory)) return false;
        faults.installed = true;
    }
    const auto begin = reinterpret_cast<uint64_t>(address);
    size_t n = 0;
    while (n < faults.count && faults.ranges[n].begin != begin) n++;
    if (n == faults.ranges.size()) return false;
    faults.ranges[n] = {begin, begin + bytes, handler, opaque};
    if (n == faults.count) faults.count++;
    return true;
}

// The checkpoint: vCPU 0's, its handler at the trap.
struct checkpoint_state {
    host_memory::fault_handler handler{};
    void *opaque{};
} checkpoint;

bool on_checkpoint(void *, uint64_t address, fault_context &context) {
    return checkpoint.handler(checkpoint.opaque, address, host_memory::fault_access::write, context) !=
           host_memory::fault_result::not_ours;
}

bool set_checkpoint(void *page, host_memory::fault_handler handler, void *opaque) {
    checkpoint = {handler, opaque};
    return set_checkpoint_page(page, page ? &on_checkpoint : nullptr, nullptr);
}

bool arm_checkpoint() { return protect_checkpoint(); }
void disarm_checkpoint() { unprotect_checkpoint(); }

// The timer: the service timer's handler, its return the next compare.
struct timer_state {
    uint64_t (*handler)(void *, uint64_t){};
    void *opaque{};
} timer;

uint64_t on_timer(void *, uint64_t, uint64_t counter, const timer_registers &) {
    return timer.handler ? timer.handler(timer.opaque, counter) : 0;
}

bool set_timer(uint64_t (*handler)(void *, uint64_t), void *opaque) {
    timer = {handler, opaque};
    set_timer_handler(handler ? &on_timer : nullptr, nullptr);
    return true;
}

// Host services: the machines' slots (0 to 3).
struct service_slot {
    int (*handler)(void *, void *){};
    void *opaque{};
};
std::array<service_slot, static_cast<size_t>(host_service::count)> services;

int invoke_service(void *slot, void *request) noexcept {
    auto &s = *static_cast<service_slot *>(slot);
    return s.handler(s.opaque, request);
}

bool set_service(unsigned id, size_t request_bytes, int (*handler)(void *, void *), void *opaque) {
    if (id >= services.size() || !handler) return false;
    services[id] = {handler, opaque};
    return set_host_service(static_cast<host_service>(id), {&services[id], request_bytes, &invoke_service});
}

int call_service(unsigned id, void *request) { return call_host_service(static_cast<host_service>(id), request); }

MIR_code_alloc *code_memory_allocator() { return code_memory::allocator(); }

const host_memory::host table{
    .name = "hvf",
    .capabilities = &host_capabilities,
    .prepare = &prepare,
    .run = &enter,
    .abandoned_reason = &abandoned_reason,
    .reserve = &reserve,
    .mapping = &mapping,
    .set_fault_handler = &set_fault_handler,
    .set_checkpoint = &set_checkpoint,
    .arm_checkpoint = &arm_checkpoint,
    .disarm_checkpoint = &disarm_checkpoint,
    .set_timer = &set_timer,
    .schedule_timer = &schedule_service_timer,
    .counter = &guest_counter,
    .counter_frequency = &guest_counter_frequency,
    .set_service = &set_service,
    .call_service = &call_service,
    .code_memory = &code_memory_allocator,
};
} // namespace

const host_memory::host &host_table() { return table; }
} // namespace el1
#endif
