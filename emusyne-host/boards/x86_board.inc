// The PC's and the Xbox's board on a resident host: the x86 host MMU's mapping backend over the
// host's verbs, the guest code's faults, the machines' dynamic timing and the teardown. A fragment,
// included inside the host's namespace, where the runtime's names are the host's, after the host's
// own pieces. One section per kind of host: in-process on AArch64 (Linux, Android; the includer
// defines X86_BOARD_IN_PROCESS), x86-64 (WHP, KVM), where x86 runs as para, and AArch64 (HVF),
// where it is translated.
#if defined(X86_BOARD_IN_PROCESS)
// In-process, AArch64 (Linux and Android, no VM): the machine runs in this process, faults arrive
// as signals through the x86 host MMU, and the Xbox's dynamic timing is the process host's.
namespace {
XBOX::core *dynamic_xbox{};
uint64_t xbox_dynamic_timer(void *opaque, uint64_t pc, uint64_t counter, const timer_registers &registers) {
    return static_cast<XBOX::core *>(opaque)->dynamic_timer_interrupt(pc, counter, false, registers);
}

uint64_t xbox_renderer_wake(void *opaque, uint64_t pc, uint64_t counter, const timer_registers &registers) {
    if (!static_cast<XBOX::core *>(opaque)->dynamic_renderer_woke(false)) return 0;
    return xbox_dynamic_timer(opaque, pc, counter, registers);
}

bool xbox_dynamic_checkpoint(void *opaque, u64 address, u64 *gprs, u64 &pc) {
    auto *xbox = static_cast<XBOX::core *>(opaque);
    const auto offset = static_cast<u32>(address - reinterpret_cast<u64>(xbox->checkpoint_page()));
    xbox->dynamic.checkpoints++;
    if (offset == X86::dynamic_exit_checkpoint_offset) {
        const u64 exit = xbox->cpu.native_checkpoint_exit(pc);
        if (!exit) return false;
        pc = exit;
    } else xbox->cpu.dynamic_checkpoint(offset, pc, gprs);
    unprotect_checkpoint();
    return true;
}

// The APU thread's wait. The CPU publishes with a plain store, which clears this core's exclusive
// monitor and so ends the WFE; the event stream and the bound cover a wake lost between the load and
// the WFE.
void apu_thread_wait(const volatile u64 *word, u64 seen, u32 us) {
    const u64 deadline = guest_counter() + guest_counter_frequency() * us / 1'000'000;
    for (;;) {
        u64 value;
        __asm__ __volatile__("ldaxr %0, [%1]" : "=r"(value) : "r"(word) : "memory");
        if (value != seen) break;
        __asm__ __volatile__("wfe" ::: "memory");
        if (guest_counter() >= deadline) break;
    }
    __asm__ __volatile__("clrex" ::: "memory");
}

int xbox_host_call(int (*fn)(void *), void *context) { return fn(context); }

void release_xbox(void *board) {
    if (board != dynamic_xbox) return;
    set_timer_handlers(nullptr, nullptr, nullptr);
    unschedule_service_timer();
    X86::host_mmu::set_checkpoint_handler(nullptr, nullptr, nullptr);
    set_checkpoint_page(nullptr);
    dynamic_xbox = nullptr;
}
} // namespace

bool install_xbox_dynamic(XBOX::core *xbox) {
    if (!xbox) return false;
    const uint64_t hz = guest_counter_frequency();
    u8 *const page = xbox->checkpoint_page();
    const char *failed = !hz                                                  ? "no counter frequency"
        : !page                                                               ? "the CPU has no adjacent checkpoint page"
        : !set_timer_handlers(&xbox_dynamic_timer, &xbox_renderer_wake, xbox) ? "no service signal" : nullptr;
    if (failed) {
        std::fprintf(stderr, "[process-host] cannot install the Xbox's dynamic timing: %s\n", failed);
        return false;
    }
    set_checkpoint_page(page);
    X86::host_mmu::set_checkpoint_handler(page, &xbox_dynamic_checkpoint, xbox);
    dynamic_xbox = xbox;
    auto &host = xbox->dynamic.host;
    host.counter = &guest_counter;
    host.counter_hz = hz;
    host.arm = &schedule_service_timer;
    host.disarm = &unschedule_service_timer;
    host.wait_until = &wait_until;
    host.halt_until_event = &halt_until_event;
    host.unprotect_checkpoint = &unprotect_checkpoint;
    host.release = &release_xbox;
    host.watchdog_ticks = service_watchdog_ticks();
    host.hold_spin_ticks = hz * 100 / 1'000'000;
    host.wake = &request_wake;
    xbox->set_apu_thread_host(&apu_thread_wait, &use_every_core, &nap);
#if defined(__ANDROID__)
    jsm::mir_code::prepare_compiler_thread = [] { use_every_core(); return true; };
#endif
    xbox->host_call = &xbox_host_call;
    xbox->dynamic_host_ready = true;
    xbox->start_apu_thread();
    std::fprintf(stderr, "[process-host] Xbox dynamic timing: counter %llu Hz, clock thread, service signal\n",
                 static_cast<unsigned long long>(hz));
    return true;
}
#elif defined(__x86_64__)
// x86-64 (WHP, KVM). The host's own, before this:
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
#else
// AArch64 (HVF): x86 runs translated, so faults are data aborts with a syndrome, a checkpoint
// leaves through the translator's exit, the timer is the generic timer's and waits are WFI.
// The host's own, before this: reserve_window (its address-space reservation),
// register_thread_memory (a thread's memory made the VM's), and for the Xbox apu_thread_wait,
// apu_thread_setup, dsp_sleep and dsp_wake.
namespace {
using x86_resident::alias_bytes;
using x86_resident::alias_capacity;
using x86_resident::file_span;
using x86_resident::alias_span;
struct adapter {
    std::vector<file_span> files;
    bool add_file(const file_span &f) {
        files.push_back(f);
        return true;
    }
    std::span<const file_span> file_list() const { return files; }
    uint8_t *alias_pool{};
    std::array<alias_span, alias_capacity> aliases{};
    size_t aliases_used{};
    std::array<uint16_t, alias_capacity> free_slots{};
    size_t free_count{};
} state;

struct continuation {
    cpu_fault_handler handler{};
    void *opaque{};
    fault_context pending{};
    uint64_t pending_address{};
    uint64_t pending_syndrome{}; // ESR_EL1: its WnR is the fault's direction
} faults;

struct hvf_verbs {
    static constexpr const char *tag = "[el1-pc]";
    static bool register_backing(void *address, size_t bytes) { return add_resident_memory_backing(address, bytes); }
    static bool register_window(void *address, size_t bytes) { return add_resident_memory_window(address, bytes); }
    static bool register_reserved(void *address, size_t bytes) {
        return add_resident_memory_window(address, bytes) ||
               unmap_resident_memory(reinterpret_cast<uint64_t>(address), bytes);
    }
    static void *reserve(size_t bytes) { return reserve_window(bytes); }
    static bool map(uint64_t va, const void *host, size_t bytes, bool writable) {
        return map_resident_memory(va, host, bytes, writable);
    }
    static bool protect(uint64_t va, size_t bytes, bool readable, bool writable) {
        return protect_resident_memory(va, bytes, readable, writable);
    }
    static bool unmap(uint64_t va, size_t bytes) { return unmap_resident_memory(va, bytes); }
};
using mapper = x86_resident::mappings<hvf_verbs, adapter>;

[[noreturn]] void fault_continuation(continuation *s) {
    fault_context saved = s->pending;
    const uint64_t address = s->pending_address;
    if (!s->handler(s->opaque, address, saved)) {
        std::fprintf(stderr, "[el1-pc] unowned fault address=%llx pc=%llx%s\n",
                     static_cast<unsigned long long>(address), static_cast<unsigned long long>(saved.pc),
                     code_memory::contains(saved.pc, 4) ? " (generated code)" : "");
        if (!code_memory::contains(saved.pc, 4)) {
            Dl_info di{};
            dladdr(reinterpret_cast<void *>(saved.pc), &di);
            std::fprintf(stderr, "[el1-pc]   pc is %s+%#llx in %s\n", di.dli_sname ? di.dli_sname : "?",
                         static_cast<unsigned long long>(saved.pc - reinterpret_cast<uint64_t>(di.dli_saddr)),
                         di.dli_fname && std::strrchr(di.dli_fname, '/') ? std::strrchr(di.dli_fname, '/') + 1 : "?");
        }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        for (size_t n = 0; n < saved.gpr.size(); ++n)
            std::fprintf(stderr, "[el1-pc] x%zu=%016llx\n", n,
                         static_cast<unsigned long long>(saved.gpr[n]));
        std::fprintf(stderr, "[el1-pc] sp=%016llx pstate=%016llx\n",
                     static_cast<unsigned long long>(saved.sp),
                     static_cast<unsigned long long>(saved.pstate));
        if ((saved.pc & 3u) == 0 && saved.pc >= 64 &&
            code_memory::contains(saved.pc - 64, 128)) {
            for (size_t n = 0; n < 32; ++n) {
                const uintptr_t at = saved.pc - 64 + n * sizeof(uint32_t);
                uint32_t word{};
                std::memcpy(&word, reinterpret_cast<const void *>(at), sizeof(word));
                std::fprintf(stderr, "[el1-pc] code %016llx: %08x%s\n",
                             static_cast<unsigned long long>(at), word,
                             at == saved.pc ? " <- pc" : "");
            }
        }
        const uint64_t carrier = saved.gpr[24];
        if ((carrier & 3u) == 0 && carrier >= 16 &&
            code_memory::contains(carrier - 16, 32)) {
            for (size_t n = 0; n < 8; ++n) {
                const uintptr_t at = carrier - 16 + n * sizeof(uint32_t);
                uint32_t word{};
                std::memcpy(&word, reinterpret_cast<const void *>(at), sizeof(word));
                std::fprintf(stderr, "[el1-pc] x24-code %016llx: %08x%s\n",
                             static_cast<unsigned long long>(at), word,
                             at == carrier ? " <- x24" : "");
            }
        }
#endif
        std::abort();
    }
    el1_resume_fault_context(&saved);
}

bool fault(void *opaque, uint64_t address, uint64_t syndrome, fault_context &context) {
    auto &s = *static_cast<continuation *>(opaque);
    s.pending = context;
    s.pending_address = address;
    s.pending_syndrome = syndrome;
    resume_in_c(context, &s, &fault_continuation);
    return true;
}

bool pc_fault(void *, uint64_t address, fault_context &saved) {
    return X86::host_mmu::handle_resident_fault(address, saved.gpr.data(), saved.pc,
                                              saved.simd_low.data(), &saved.pc, &saved.pstate, nullptr,
                                              ((faults.pending_syndrome >> 6) & 1) << 1);
}
}

bool install_cpu_faults(cpu_fault_handler handler, void *opaque) {
    if (!handler) return false;
    faults.handler = handler;
    faults.opaque = opaque;
    const resident_memory_backend memory{&faults, &fault};
    return set_resident_memory_backend(&memory);
}

bool install_pc_memory() {
    g_work_pool.start_default();
    if (!g_work_pool.prepare_workers(register_thread_memory)) return false;
    g_work_pool.seal_size();
    state.files.reserve(8);
    state.alias_pool = static_cast<uint8_t *>(::mmap(nullptr, alias_bytes * alias_capacity,
        PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0));
    if (state.alias_pool == MAP_FAILED ||
        !add_resident_memory_backing(state.alias_pool, alias_bytes * alias_capacity)) return false;
    x86_resident::free_every_alias_slot(state);
    if (!install_cpu_faults(&pc_fault, nullptr)) return false;
    const X86::host_mmu::mapping_backend mappings{
        &state, &mapper::backing, &mapper::window, &mapper::map, &mapper::protect, &mapper::unmap};
    return X86::host_mmu::install_mapping_backend(mappings);
}

namespace {
void dynamic_wait_until(uint64_t counter) {
    schedule_service_timer(counter);
    while (guest_counter() < counter) asm volatile("wfi" ::: "memory");
}
#if EMUSYNE_HAS_CORE(pc) || EMUSYNE_HAS_CORE(xbox)
DYNAMIC::host_timer el1_host_timer(uint64_t hz) {
    DYNAMIC::host_timer host;
    host.counter = &guest_counter;
    host.thread_counter = &host_thread_counter;
    host.counter_hz = hz;
    host.arm = &schedule_service_timer;
    host.disarm = &unschedule_service_timer;
    host.wait_until = &dynamic_wait_until;
    host.unprotect_checkpoint = &unprotect_checkpoint;
    host.watchdog_ticks = std::max<uint64_t>(1, hz / 50'000);
    // M4: a sleep wakes 5-10 us late, rarely 50: WFI, the host thread's real-time wait.
    host.hold_spin_ticks = hz * 50 / 1'000'000;
    return host;
}

template<class Cpu>
bool take_checkpoint(Cpu &cpu, const u8 *page, uint64_t address, fault_context &context, u64 &hits) {
    const auto offset = static_cast<u32>(address - reinterpret_cast<uint64_t>(page));
    hits++;
    if (offset == X86::dynamic_exit_checkpoint_offset) {
        const uint64_t exit = cpu.native_checkpoint_exit(context.pc);
        if (!exit) return false;
        context.pc = exit;
    } else cpu.dynamic_checkpoint(offset, context.pc, context.gpr.data());
    unprotect_checkpoint();
    return true;
}
#endif
#if EMUSYNE_HAS_CORE(pc)
uint64_t dynamic_timer(void *opaque, uint64_t pc, uint64_t counter, const timer_registers &registers) {
    auto *core = static_cast<PC::core *>(opaque);
    return core->dynamic_timer_interrupt(pc, counter, code_memory::contains(pc, 4), registers);
}

bool dynamic_checkpoint(void *opaque, uint64_t address, fault_context &context) {
    auto *core = static_cast<PC::core *>(opaque);
    const u8 *const page = core->cpu.checkpoint_page();
    return core->cpu.visit(
        [&](auto &cpu) { return take_checkpoint(cpu, page, address, context, core->dynamic_service.checkpoints); });
}
#endif
}

#if EMUSYNE_HAS_CORE(pc)
bool install_pc_dynamic(PC::core *pc) {
    if (!pc) return false;
    const uint64_t hz = guest_counter_frequency();
    if (!hz) return false;
    u8 *const page = pc->cpu.checkpoint_page();
    if (!page || !set_checkpoint_page(page, &dynamic_checkpoint, pc)) return false;
    pc->clock.host = el1_host_timer(hz);
    set_timer_handler(&dynamic_timer, pc);
    pc->dynamic_host_ready = true;
    return true;
}
#endif

#if EMUSYNE_HAS_CORE(xbox)
namespace {
uint64_t xbox_dynamic_timer(void *opaque, uint64_t pc, uint64_t counter, const timer_registers &registers) {
    auto *xbox = static_cast<XBOX::core *>(opaque);
    const bool generated = code_memory::contains(pc, 4);
    if (generated && xbox->dynamic_in_place_wanted() && xbox->cpu.native_guest_code(pc) &&
        registers.enter_in_place())
        return 0;
    return xbox->dynamic_timer_interrupt(pc, counter, generated, registers);
}

void xbox_in_place(void *opaque, const fault_context &context) {
    struct { bool protect_checkpoint() const { return false; } } registers;
    if (const uint64_t next = static_cast<XBOX::core *>(opaque)->dynamic_in_place(context.pc, registers))
        schedule_service_timer(next);
}

bool xbox_dynamic_checkpoint(void *opaque, uint64_t address, fault_context &context) {
    auto *xbox = static_cast<XBOX::core *>(opaque);
    return take_checkpoint(xbox->cpu, xbox->checkpoint_page(), address, context, xbox->dynamic.checkpoints);
}
}

static int xbox_host_call(int (*fn)(void *), void *context) {
    host_call_request request{fn, context};
    return call_host_service(host_service::host_call, &request);
}

bool install_xbox_dynamic(XBOX::core *xbox) {
    if (!xbox) return false;
    const uint64_t hz = guest_counter_frequency();
    if (!hz) return false;
    u8 *const page = xbox->checkpoint_page();
    if (!page || !set_checkpoint_page(page, &xbox_dynamic_checkpoint, xbox)) return false;
    xbox->dynamic.host = el1_host_timer(hz);
    set_in_place_service(&xbox_in_place, xbox);
    set_timer_handler(&xbox_dynamic_timer, xbox);
    xbox->set_apu_thread_host(&apu_thread_wait, &apu_thread_setup, nullptr, &dsp_sleep, &dsp_wake);
    xbox->host_call = &xbox_host_call;
    xbox->dynamic_host_ready = true;
    xbox->start_apu_thread();
    return true;
}
#endif

void remove_pc_memory() {
    set_timer_handler(nullptr, nullptr);
    set_in_place_service(nullptr, nullptr);
    set_checkpoint_page(nullptr, nullptr, nullptr);
    X86::host_mmu::remove_mapping_backend();
    const auto stats = get_resident_memory_stats();
    std::fprintf(stderr, "[el1-pc] resident faults=%llu mapped-pages=%llu tables=%llu "
                         "private-aperture-pages=%zu\n",
        static_cast<unsigned long long>(stats.faults),
        static_cast<unsigned long long>(stats.mappings),
        static_cast<unsigned long long>(stats.table_bytes), state.aliases_used);
    if (restartable()) {
        if (state.alias_pool) ::munmap(state.alias_pool, alias_bytes * alias_capacity);
        state = adapter{};
        faults = continuation{};
    }
}
#endif
