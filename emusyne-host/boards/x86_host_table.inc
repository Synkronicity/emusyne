// The host interface's table (services.h's host) for an x86-64 resident runtime (WHP, KVM), over its
// own API. Included inside namespace el1's unnamed namespace after the includer names:
//   rt, the runtime's namespace (and rt::code_memory); table_name;
//   prepare_runtime(), what the runtime needs ready first; run_guest, how fn(arg) runs in the VM (the
//   runtime's own enter, or el1::enter where that adds the setup a run needs);
//   reserve_address_space(bytes) and release_address_space(at, bytes), the host side's own;
//   unclaimed(saved), which stops the VM over a fault nothing claimed (naming it where it can);
//   resume(saved), which continues the guest from a context.
bool prepare() { return prepare_runtime(); }

// The host's side only: inside the VM, address space is the runtime's reserve service's.
void *reserve(size_t bytes) {
    if (rt::resident()) return nullptr;
    void *at = reserve_address_space(bytes);
    if (!at) return nullptr;
    if (rt::unmap_memory(reinterpret_cast<uint64_t>(at), bytes)) return at;
    release_address_space(at, bytes);
    return nullptr;
}

// In the image, not the heap: the guest reads it from inside the VM, which sees no host heap the runtime
// did not register (as the x86 board's adapter keeps its own).
struct mappings_state {
    std::array<x86_resident::file_span, 8> files{};
    size_t files_used{};
    bool add_file(const x86_resident::file_span &f) {
        size_t kept = 0;
        for (size_t n = 0; n < files_used; n++) {
            const auto &old = files[n];
            if (!(old.fd == f.fd && old.offset < f.offset + f.bytes && f.offset < old.offset + old.bytes))
                files[kept++] = old;
        }
        files_used = kept;
        if (files_used == files.size()) return false;
        files[files_used++] = f;
        return true;
    }
    std::span<const x86_resident::file_span> file_list() const { return {files.data(), files_used}; }
    uint8_t *alias_pool{};
    std::array<x86_resident::alias_span, x86_resident::alias_capacity> aliases{};
    size_t aliases_used{};
    std::array<uint16_t, x86_resident::alias_capacity> free_slots{};
    size_t free_count{};
} mappings_held;

struct verbs {
    static constexpr const char *tag = "[x86-host]";
    static bool register_backing(void *address, size_t bytes) { return rt::add_memory(address, bytes, true); }
    static bool register_window(void *address, size_t bytes) {
        return rt::unmap_memory(reinterpret_cast<uint64_t>(address), bytes);
    }
    static bool register_reserved(void *address, size_t bytes) { return register_window(address, bytes); }
    static void *reserve(size_t) { return MAP_FAILED; }
    static bool map(uint64_t va, const void *host, size_t bytes, bool writable) {
        return rt::map_memory(va, host, bytes, writable);
    }
    static bool protect(uint64_t va, size_t bytes, bool readable, bool writable) {
        return rt::protect_memory(va, bytes, readable, writable);
    }
    static bool unmap(uint64_t va, size_t bytes) { return rt::unmap_memory(va, bytes); }
};
using mapper = x86_resident::mappings<verbs, mappings_state>;

host_memory::mapping_backend mapping() {
    return {&mappings_held, &mapper::backing, &mapper::window, &mapper::map, &mapper::protect, &mapper::unmap, nullptr};
}

// Faults: the runtime's one handler, the ranges' handlers called from a continuation in C.
struct fault_range {
    uint64_t begin{}, end{};
    host_memory::fault_handler handler{};
    void *opaque{};
};
struct fault_state {
    std::array<fault_range, 8> ranges{};
    size_t count{};
    bool installed{};
    rt::fault_context pending{};
} faults;

// Every page fault the runtime hands over continues here, in C, as the x86 board's do: a fault in no
// range is said (where it was, and what ranges there are) before the VM stops over it.
[[noreturn]] void fault_continuation(fault_state *s) {
    rt::fault_context saved = s->pending;
    const fault_range *range = nullptr;
    for (size_t n = 0; n < s->count && !range; n++)
        if (saved.address >= s->ranges[n].begin && saved.address < s->ranges[n].end) range = &s->ranges[n];
    if (!range) {
        std::fprintf(stderr, "%s a fault in no range: address %#llx error %#llx pc %#llx; %zu ranges",
                     table_name, static_cast<unsigned long long>(saved.address),
                     static_cast<unsigned long long>(saved.error), static_cast<unsigned long long>(saved.pc), s->count);
        for (size_t n = 0; n < s->count; n++)
            std::fprintf(stderr, " [%#llx, %#llx)", static_cast<unsigned long long>(s->ranges[n].begin),
                         static_cast<unsigned long long>(s->ranges[n].end));
        std::fprintf(stderr, "\n");
        unclaimed(saved);
    }
    // The page fault's error code: bit 1, a write.
    const auto access = saved.error & 2 ? host_memory::fault_access::write : host_memory::fault_access::read;
    if (range->handler(range->opaque, saved.address, access, saved) == host_memory::fault_result::not_ours) {
        saved = s->pending;
        unclaimed(saved);
    }
    resume(saved);
}

bool on_fault(void *opaque, rt::fault_context &context) {
    auto &s = *static_cast<fault_state *>(opaque);
    if (context.error >= 0x10000) return false; // not a page fault (fault_contexts.h's markers)
    s.pending = context;
    // C code: DF clear, and no single step.
    context.flags &= ~(uint64_t{1} << 10 | uint64_t{1} << 8);
    rt::resume_in_c(context, &s, &fault_continuation);
    return true;
}

// A range set again (a machine started again) replaces its old self.
bool set_fault_handler(void *address, size_t bytes, host_memory::fault_handler handler, void *opaque) {
    if (!handler || !bytes) return false;
    if (!faults.installed) {
        if (!rt::set_fault_handler(&faults, &on_fault)) return false;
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

struct checkpoint_state {
    host_memory::fault_handler handler{};
    void *opaque{};
} checkpoint;

bool on_checkpoint(void *, uint64_t address, rt::fault_context &context) {
    return checkpoint.handler(checkpoint.opaque, address, host_memory::fault_access::write, context) !=
           host_memory::fault_result::not_ours;
}

bool set_checkpoint(void *page, host_memory::fault_handler handler, void *opaque) {
    checkpoint = {handler, opaque};
    return rt::set_checkpoint_page(page, page ? &on_checkpoint : nullptr, nullptr);
}

bool arm_checkpoint() { return rt::protect_checkpoint(); }
void disarm_checkpoint() { rt::unprotect_checkpoint(); }

struct timer_state {
    uint64_t (*handler)(void *, uint64_t){};
    void *opaque{};
} timer;

uint64_t on_timer(void *, uint64_t, uint64_t counter, const rt::timer_registers &) {
    return timer.handler ? timer.handler(timer.opaque, counter) : 0;
}

bool set_timer(uint64_t (*handler)(void *, uint64_t), void *opaque) {
    timer = {handler, opaque};
    return rt::set_timer_handler(handler ? &on_timer : nullptr, nullptr);
}

struct service_slot {
    int (*handler)(void *, void *){};
    void *opaque{};
};
std::array<service_slot, host_memory::service_id::machine_count> services;

int invoke_service(void *slot, void *request) noexcept {
    auto &s = *static_cast<service_slot *>(slot);
    return s.handler(s.opaque, request);
}

bool set_service(unsigned id, size_t request_bytes, int (*handler)(void *, void *), void *opaque) {
    if (id >= services.size() || !handler) return false;
    services[id] = {handler, opaque};
    return rt::set_host_service(id, {&services[id], request_bytes, &invoke_service});
}

int call_service(unsigned id, void *request) { return rt::call_host_service(id, request); }

MIR_code_alloc *code_memory_allocator() { return rt::code_memory::allocator(); }

const host_memory::host table{
    .name = table_name,
    .capabilities = &host_capabilities,
    .prepare = &prepare,
    .run = run_guest,
    .abandoned_reason = &rt::abandoned_reason,
    .reserve = &reserve,
    .mapping = &mapping,
    .set_fault_handler = &set_fault_handler,
    .set_checkpoint = &set_checkpoint,
    .arm_checkpoint = &arm_checkpoint,
    .disarm_checkpoint = &disarm_checkpoint,
    .set_timer = &set_timer,
    .schedule_timer = &rt::schedule_service_timer,
    .counter = &rt::guest_counter,
    .counter_frequency = &rt::guest_counter_frequency,
    .set_service = &set_service,
    .call_service = &call_service,
    .code_memory = &code_memory_allocator,
};
