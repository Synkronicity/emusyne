// The PC's and the Xbox's board on an x86-64 resident host (WHP, KVM): the x86 host MMU's mapping
// backend over the host's verbs, the guest code's faults, the machines' dynamic timing and the
// teardown. A fragment, included inside the host's namespace, where the runtime's names (add_memory,
// map_memory, resident, set_checkpoint_page...) are the host's, after the host's own pieces:
//   namespace host, the runtime's own namespace;
//   X86_BOARD_TAG, X86_BOARD_APIC and X86_BOARD_HYBRID, its log tags;
//   commit_backing; allocate_alias_pool and release_alias_pool; after_dsp_window and
//   after_install, install_pc_memory's host steps;
//   guard_fpu for each machine (the FPU guard page, where the host has one);
//   host_reserve, the reserve service's host side; board_diagnostics, whether the teardown's counts
//   print; the fault hooks x86_resident_faults.inc names.
// It declares report_xbox_timing, the teardown's Xbox counts, which the host defines after it.
namespace {
using el1::x86_resident::alias_bytes;
using el1::x86_resident::alias_capacity;
using el1::x86_resident::file_span;
using el1::x86_resident::alias_span;
struct adapter {
    std::array<file_span, 8> files{};
    size_t files_used{};
    bool add_file(const file_span &f);
    std::span<const file_span> file_list() const { return {files.data(), files_used}; }
    uint8_t *alias_pool{};
    std::array<alias_span, alias_capacity> aliases{};
    size_t aliases_used{};
    std::array<uint16_t, alias_capacity> free_slots{};
    size_t free_count{};
    fault_context pending{};
    uint64_t pending_address{};
} state;
void *ram_backing{};
size_t ram_backing_bytes{};
bool adapter::add_file(const file_span &f) {
    if (files_used == files.size()) return false;
    files[files_used++] = f;
    if (f.offset == 0) {
        ram_backing = f.host;
        ram_backing_bytes = f.bytes;
    }
    return true;
}
bool ram_write_log_attached{};

using el1::x86_resident::reserve_request;
constexpr unsigned reserve_service = host_memory::service_id::reserve;

void *reserve_window_at(size_t bytes, void *at) {
    reserve_request request{bytes, nullptr, at};
    if (resident()) {
        if (call_host_service(reserve_service, &request)) return MAP_FAILED;
    } else if (host_reserve(nullptr, &request)) return MAP_FAILED;
    return request.result;
}

void *reserve_window(size_t bytes) { return reserve_window_at(bytes, nullptr); }

struct verbs {
    static constexpr const char *tag = X86_BOARD_TAG;
    static constexpr auto guest_counter = &host::guest_counter;
    static constexpr auto schedule_service_timer = &host::schedule_service_timer;
    static constexpr auto unschedule_service_timer = &host::unschedule_service_timer;
    static constexpr auto wait_until = &host::wait_until;
    static constexpr auto unprotect_checkpoint = &host::unprotect_checkpoint;
    static constexpr auto resident_schedule_service_timer = &host::resident_schedule_service_timer;
    static constexpr auto resident_unschedule_service_timer = &host::resident_unschedule_service_timer;
    static constexpr auto resident_wait_until = &host::resident_wait_until;
    static constexpr auto resident_halt_until_event = &host::resident_halt_until_event;
    static constexpr auto request_resident_wake = &host::request_resident_wake;
    static bool resident() { return host::resident(); }
    static bool register_backing(void *address, size_t bytes) { return add_memory(address, bytes, true); }
    static bool register_window(void *address, size_t bytes) {
        return unmap_memory(reinterpret_cast<uint64_t>(address), bytes);
    }
    static bool register_reserved(void *address, size_t bytes) {
        return unmap_memory(reinterpret_cast<uint64_t>(address), bytes);
    }
    static void *reserve(size_t bytes) { return reserve_window(bytes); }
    static void *reserve_at(size_t bytes, void *at) { return reserve_window_at(bytes, at); }
    static bool map(uint64_t va, const void *host, size_t bytes, bool writable) {
        return map_memory(va, host, bytes, writable);
    }
    static bool protect(uint64_t va, size_t bytes, bool readable, bool writable) {
        return protect_memory(va, bytes, readable, writable);
    }
    static bool unmap(uint64_t va, size_t bytes) { return unmap_memory(va, bytes); }
};
using mapper = el1::x86_resident::mappings<verbs, adapter>;

#include "x86_resident_faults.inc"
void report_xbox_timing();

bool fault(void *opaque, fault_context &context) {
    auto &s = *static_cast<adapter *>(opaque);
    s.pending = context;
    s.pending_address = context.address;
    // C code: DF clear, its argument in the first argument register, a stack below the interrupted
    // code's red zone.
    context.flags &= ~(uint64_t{1} << 10 | uint64_t{1} << 8); // DF, and TF
    resume_in_c(context, &s, &fault_continuation);
    return true;
}
}

bool install_pc_memory() {
    if (!initialized() && !prepare_vm()) return false;
    if (state.alias_pool) release_alias_pool(state.alias_pool);
    state = adapter{};
    state.alias_pool = allocate_alias_pool();
    if (!state.alias_pool || !add_memory(state.alias_pool, alias_bytes * alias_capacity, true)) return false;
    el1::x86_resident::free_every_alias_slot(state);
    if (!set_fault_handler(&state, &fault)) return false;
#if EMUSYNE_HAS_CORE(xbox)
    DSP56300::JIT::install_window_backend(el1::x86_resident::dsp_window<verbs>());
#endif
    after_dsp_window();
    const X86::host_mmu::mapping_backend mappings{
        &state, &mapper::backing, &mapper::window, &mapper::map, &mapper::protect, &mapper::unmap,
        &commit_backing};
    const bool installed = X86::host_mmu::install_mapping_backend(mappings);
    X86::native_recovery::divide_error_ready = installed;
    X86::native_recovery::alignment_error_ready = installed;
    const char *fp_errors = test_env("PARA_FP_ERRORS");
    X86::host_fp_errors = installed && !(fp_errors && !std::strcmp(fp_errors, "0"));
    after_install();
    return installed;
}

namespace {
#include "x86_resident_xbox_dynamic.inc"
}

bool install_xbox_dynamic(XBOX::core *xbox) {
    if (!xbox) return false;
    guard_fpu(xbox);
    u8 *const page = xbox->checkpoint_page();
    const char *failed = !page                                       ? "the CPU has no adjacent checkpoint page"
        : !set_checkpoint_page(page, &xbox_dynamic_checkpoint, xbox) ? "the checkpoint page is misaligned"
        : !set_resident_timer_handler(&xbox_dynamic_timer, xbox)     ? "no resident service timer"
        : !set_resident_wake_handler(&xbox_renderer_wake, xbox)      ? "no resident wake"
        : !guest_counter_frequency()                                 ? "no counter frequency" : nullptr;
    if (failed) {
        std::fprintf(stderr, X86_BOARD_APIC " cannot install the Xbox's dynamic timing: %s\n", failed);
        return false;
    }
    const uint64_t hz = guest_counter_frequency();
    auto &host = xbox->dynamic.host;
    el1::x86_resident::fill_resident_timer<verbs>(host, hz);
    dynamic_xbox = xbox;
    xbox->set_apu_thread_host([](const volatile u64 *word, u64 seen, u32 us) { host_wait_for_change(word, seen, us); },
                              nullptr, &resident_nap);
    xbox->dynamic_host_ready = true;
    xbox->start_apu_thread();
    return true;
}

#if EMUSYNE_HAS_CORE(pc)
namespace {
#include "x86_resident_pc_dynamic.inc"
}

bool install_pc_dynamic(PC::core *pc) {
    if (!pc) return false;
    guard_fpu(pc);
    u8 *const page = pc->cpu.checkpoint_page();
    const char *failed = !page                                ? "the selected core has no adjacent checkpoint page"
        : !set_checkpoint_page(page, &dynamic_checkpoint, pc) ? "the checkpoint page is misaligned"
        : !set_timer_handler(&dynamic_timer, pc)              ? "the service timer did not start"
        : !guest_counter_frequency()                          ? "no counter frequency" : nullptr;
    if (failed) {
        std::fprintf(stderr, X86_BOARD_HYBRID " cannot install dynamic timing: %s (page %p)\n",
                     failed, static_cast<void *>(page));
        return false;
    }
    const uint64_t hz = guest_counter_frequency();
    auto &host = pc->clock.host;
    el1::x86_resident::fill_dynamic_timer<verbs>(host, hz);
    pc->cpu.visit([](auto &cpu) { cpu.dynamic_poll_target = service_timer_target(); });
    dynamic_pc = pc;
    pc->dynamic_host_ready = true;
    return true;
}
#endif

void remove_pc_memory() {
    if (ram_write_log_attached) jsm::g_ram_write_log.detach();
    ram_write_log_attached = false;
    ram_backing = nullptr;
    ram_backing_bytes = 0;
    if (dynamic_xbox) {
        report_xbox_timing();
        dynamic_xbox = nullptr;
    }
    set_resident_timer_handler(nullptr, nullptr);
    set_resident_wake_handler(nullptr, nullptr);
#if EMUSYNE_HAS_CORE(pc)
    if (dynamic_pc) {
        if (board_diagnostics()) dynamic_pc->cpu.visit([](auto &cpu) {
            std::fprintf(stderr, X86_BOARD_HYBRID " slices ended by the CPU's own poll=%llu "
                                 "(breaks requested from helper cells=%llu)\n",
                         static_cast<unsigned long long>(cpu.dynamic_poll_stops),
                         static_cast<unsigned long long>(cpu.dynamic_poll_native_breaks));
        });
        dynamic_pc = nullptr;
    }
#endif
    set_timer_handler(nullptr, nullptr);
    set_checkpoint_page(nullptr, nullptr, nullptr);
    X86::native_recovery::divide_error_ready = false;
    X86::native_recovery::alignment_error_ready = false;
    X86::host_mmu::remove_mapping_backend();
}
