#include "emusyne_build_config.h"
#include <thread>
#include <vector>
#include <algorithm>
#include <unistd.h>
#include "component/cpu/x86/host_mmu/backend.h"
#include "pc_kvm.h"
#include "component/cpu/x86/native/common/recovery_exception.h"
#include "component/cpu/x86/native/common/recovery_unwind.h"
#include "system/pc/pc_bus.h"
#include "system/xbox/xbox.h"
#include "component/cpu/dsp56300/jit.h"
#include "kvm_runtime.h"
#include "kvm_code_memory.h"
#include "x86_resident.h"
#include "helpers/ram_write_log.h"
#include "sysv_unwind.h"
#include "component/cpu/x86/native/common/code_allocator.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/mman.h>
#include "helpers/test_env.h"

namespace kvm {
namespace {
using el1::x86_resident::alias_bytes;
using el1::x86_resident::alias_capacity;
using el1::x86_resident::file_span;
using el1::x86_resident::alias_span;
using el1::x86_resident::release_aliases;
struct adapter {
    std::array<file_span, 8> files{};
    size_t files_used{};
    uint8_t *alias_pool{};
    std::array<alias_span, alias_capacity> aliases{};
    size_t aliases_used{};
    std::array<uint16_t, alias_capacity> free_slots{};
    size_t free_count{};
    fault_context pending{};
    uint64_t pending_address{};
} state;
void *const mmap_failed = reinterpret_cast<void *>(-1);
void *ram_backing{};
size_t ram_backing_bytes{};
bool ram_write_log_attached{};

struct reserve_request { size_t bytes; void *result; void *at{}; };
constexpr unsigned reserve_service = 15;
int host_reserve(void *, void *request) noexcept {
    auto &r = *static_cast<reserve_request *>(request);
    void *got = mmap(r.at, r.bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE |
                     (r.at ? MAP_FIXED_NOREPLACE : 0), -1, 0);
    if (got == mmap_failed || (r.at && got != r.at)) {
        if (got != mmap_failed) munmap(got, r.bytes);
        r.result = nullptr;
        return -1;
    }
    r.result = got;
    return 0;
}

void *reserve_window_at(size_t bytes, void *at) {
    reserve_request request{bytes, nullptr, at};
    if (resident()) {
        if (call_host_service(reserve_service, &request)) return MAP_FAILED;
    } else if (host_reserve(nullptr, &request)) return MAP_FAILED;
    return request.result;
}

void *reserve_window(size_t bytes) { return reserve_window_at(bytes, nullptr); }
// Linux commits a page on its first touch, the VM's included.
int commit_backing(void *, void *, size_t) { return 0; }

bool backing(void *opaque, int fd, uint64_t offset, void *address, size_t bytes) {
    auto &s = *static_cast<adapter *>(opaque);
    if (!add_memory(address, bytes, true)) {
        std::fprintf(stderr, "[kvm-pc] cannot register backing %p + %zu (fd=%d offset=%llu)\n",
                     address, bytes, fd, static_cast<unsigned long long>(offset));
        return false;
    }
    if (s.files_used == s.files.size()) return false;
    s.files[s.files_used++] = {fd, offset, static_cast<uint8_t *>(address), bytes};
    if (offset == 0) {
        ram_backing = address;
        ram_backing_bytes = bytes;
    }
    return true;
}

bool window(void *, void *address, size_t bytes) {
    if (unmap_memory(reinterpret_cast<uint64_t>(address), bytes)) return true;
    std::fprintf(stderr, "[kvm-pc] cannot register window %p + %zu\n", address, bytes);
    return false;
}

int unmap(void *opaque, void *pointer, size_t bytes) {
    auto &s = *static_cast<adapter *>(opaque);
    const auto address = reinterpret_cast<uint64_t>(pointer);
    if (!unmap_memory(address, bytes)) return -1;
    release_aliases(s, address, bytes);
    return 0;
}

int protect(void *, void *address, size_t bytes, int prot) {
    return protect_memory(reinterpret_cast<uint64_t>(address), bytes, prot & PROT_READ, prot & PROT_WRITE) ? 0 : -1;
}

void *map(void *opaque, void *pointer, size_t bytes, int prot, int flags, int fd, uint64_t offset) {
    auto &s = *static_cast<adapter *>(opaque);
    const auto address = reinterpret_cast<uint64_t>(pointer);
    if (!(flags & MAP_FIXED)) {
        if (pointer || fd >= 0 || prot != PROT_NONE) return MAP_FAILED;
        void *reserved = reserve_window(bytes);
        if (reserved == MAP_FAILED) return reserved;
        if (!unmap_memory(reinterpret_cast<uint64_t>(reserved), bytes)) {
            std::fprintf(stderr, "[kvm-pc] unsupported context VA reservation %p + %zu\n", reserved, bytes);
            std::abort();
        }
        return reserved;
    }
    if (prot == PROT_NONE) return unmap(opaque, pointer, bytes) ? MAP_FAILED : pointer;
    if (fd >= 0) {
        for (size_t n = 0; n < s.files_used; ++n) {
            const auto &f = s.files[n];
            if (f.fd != fd || offset < f.offset || offset - f.offset >= f.bytes ||
                bytes > f.bytes - (offset - f.offset)) continue;
            if (!map_memory(address, f.host + (offset - f.offset), bytes, prot & PROT_WRITE)) return MAP_FAILED;
            release_aliases(s, address, bytes);
            return pointer;
        }
        return MAP_FAILED;
    }
    if (!(flags & MAP_ANON) || bytes != alias_bytes || prot != (PROT_READ | PROT_WRITE)) return MAP_FAILED;
    if (unmap(opaque, pointer, bytes) || !s.free_count) return MAP_FAILED;
    const auto slot = s.free_slots[--s.free_count];
    if (!map_memory(address, s.alias_pool + slot * alias_bytes, bytes, true)) {
        s.free_slots[s.free_count++] = slot;
        return MAP_FAILED;
    }
    auto where = std::lower_bound(s.aliases.begin(), s.aliases.begin() + s.aliases_used,
        address, [](const alias_span &a, uint64_t va) { return a.address < va; });
    const size_t index = static_cast<size_t>(where - s.aliases.begin());
    std::memmove(s.aliases.data() + index + 1, s.aliases.data() + index,
                 (s.aliases_used - index) * sizeof(alias_span));
    s.aliases[index] = {address, slot, 0xff};
    s.aliases_used++;
    return pointer;
}

static uint64_t nm_from_c, nm_from_para, nm_own; // TEMP
// TEMP PARA_REAL_TS_DEBUG: what's running under real TS, from a host thread every 5 s.
struct nm_site { uint64_t pc, n; unsigned char bytes[12]; };
static nm_site nm_sites[8192];
static void note_nm_site(uint64_t pc) {
    size_t i = (pc * 0x9E3779B97F4A7C15ull) >> 51;
    for (size_t k = 0; k < 8192; ++k, i = (i + 1) & 8191) {
        auto &e = nm_sites[i];
        if (!e.n) { e.pc = pc; std::memcpy(e.bytes, reinterpret_cast<const void *>(pc), 12); }
        if (e.pc == pc) { e.n++; return; }
    }
}

static void real_ts_debug_thread() {
    for (;;) {
        sleep(5);
        std::fprintf(stderr, "[real-ts] #NM from C %llu, para %llu, own %llu; guest wants TS %u\n", (unsigned long long)nm_from_c, (unsigned long long)nm_from_para, (unsigned long long)nm_own, unsigned(x86_guest_ts));
        std::fprintf(stderr, "[real-ts] why: not executing %llu, no regs %llu, no site %llu, other kind %llu, no owner %llu, cell range %llu, not FPU %llu, GUEST %llu\n", x86_nm_why[0], x86_nm_why[1], x86_nm_why[2], x86_nm_why[3], x86_nm_why[4], x86_nm_why[5], x86_nm_why[6], x86_nm_why[7]);
        for (int k = 0; k < 16; ++k) if (x86_nm_kind[k]) std::fprintf(stderr, "[real-ts] site kind %d: %llu\n", k, x86_nm_kind[k]);
        for (int k = 0; k < 512; ++k) if (x86_nm_op[k] > 1000) std::fprintf(stderr, "[real-ts] not FPU, opcode %x: %llu\n", k, x86_nm_op[k]);
        std::vector<const nm_site *> rows;
        for (const auto &e : nm_sites) if (e.n) rows.push_back(&e);
        std::sort(rows.begin(), rows.end(), [](auto *x, auto *y) { return x->n > y->n; });
        for (size_t i = 0; i < rows.size() && i < 36; ++i) {
            char hex[40]{}; for (int b = 0; b < 12; ++b) std::snprintf(hex + b * 3, 4, "%02x ", rows[i]->bytes[b]);
            std::fprintf(stderr, "[real-ts]   %llx n=%llu %s\n", (unsigned long long)rows[i]->pc, (unsigned long long)rows[i]->n, hex);
        }
    }
}

[[noreturn]] void fault_continuation(adapter *s) {
    fault_context saved = s->pending;
    const uint64_t address = s->pending_address;
    uint64_t xmm_low[16];
    for (size_t n = 0; n < 16; ++n)
        std::memcpy(&xmm_low[n], saved.fxsave.data() + 160 + 16 * n, sizeof(uint64_t));
#if EMUSYNE_HAS_CORE(xbox)
    if (saved.error < 0x10000 && XBOX::APU::DSP::JIT::handle_window_fault(address, saved.gpr.data(), saved.pc))
        kvm_resume_fault_context(&saved);
#endif
    if (saved.error == fault_context::device_not_available) {
        if (!x86_guest_ts || !code_memory::contains(saved.pc, 4)) {
            nm_from_c++; // TEMP
            saved.resume_ts(false);
            kvm_resume_fault_context(&saved);
        }
        nm_from_para++; // TEMP: less nm_own below, the guest's own
        (void)X86::host_mmu::handle_resident_device_unavailable(saved.pc, saved.gpr.data(), xmm_low, &saved.flags, saved.fxsave.data());
        nm_own++; // TEMP
        note_nm_site(saved.pc); // TEMP
        saved.flags |= 0x100;
        saved.resume_ts(false);
        kvm_resume_fault_context(&saved);
    }
    const bool stepped = saved.error == fault_context::debug_trap && (saved.flags & 0x100);
    if (stepped) {
        saved.flags &= ~uint64_t{0x100};
        saved.resume_ts(true);
    }
    const bool handled = saved.error == fault_context::divide_error
        ? X86::host_mmu::handle_resident_divide_error(saved.pc, saved.gpr.data(), xmm_low, &saved.flags, saved.fxsave.data())
        : saved.error == fault_context::general_protection
        ? X86::host_mmu::handle_resident_alignment_error(saved.pc, saved.gpr.data(), xmm_low, &saved.flags, saved.fxsave.data())
        : saved.error == fault_context::debug_trap
        ? stepped | X86::host_mmu::handle_resident_debug_trap(saved.pc, saved.gpr.data(), &saved.pc)
        : saved.error == fault_context::x87_error || saved.error == fault_context::simd_error
        ? X86::host_mmu::handle_resident_fp_error(saved.error == fault_context::x87_error ? 16 : 19, saved.pc,
                                                saved.gpr.data(), xmm_low, &saved.flags, saved.fxsave.data())
        : X86::host_mmu::handle_resident_fault(address, saved.gpr.data(), saved.pc, xmm_low, &saved.pc,
                                             &saved.flags, saved.fxsave.data(), saved.error);
    const bool page_fault = saved.error < 0x10000;
    const bool zero_view = X86::host_zero_base && address < (uint64_t{64} << 30);
    if (!handled && page_fault && !(saved.error & 1) && !zero_view && fill_memory(address))
        kvm_resume_fault_context(&saved);
    if (!handled) {
        asm volatile("mov %0, %%rsp; out %%al, $0xEB; ud2" ::"r"(&saved) : "memory");
        __builtin_unreachable();
    }
    kvm_resume_fault_context(&saved);
}

bool fault(void *opaque, fault_context &context) {
    auto &s = *static_cast<adapter *>(opaque);
    s.pending = context;
    s.pending_address = context.address;
    // C code: SysV DF clear, its argument in RDI, and a stack below the interrupted code's red zone.
    context.flags &= ~(uint64_t{1} << 10 | uint64_t{1} << 8); // DF, and TF
    context.use_c_floating_point();
    context.gpr[rdi] = reinterpret_cast<uint64_t>(&s);
    context.resume_ts(false);
    context.pc = reinterpret_cast<uint64_t>(&fault_continuation);
    context.gpr[rsp] = ((context.gpr[rsp] - red_zone_bytes - 48) & ~uint64_t{15}) - 8;
    return true;
}

bool in_code_pool(uint64_t pc, void *) noexcept { return code_memory::contains(pc, 1); }
uint64_t unwind_lookup(uint64_t pc, const uint64_t *gprs) noexcept {
    return sysv_unwind::return_pc(pc, gprs, &in_code_pool, nullptr);
}
}

bool prepare_vm() {
    if (!initialize() || !code_memory::initialize() ||
        !set_host_service(reserve_service, {nullptr, sizeof(reserve_request), &host_reserve})) return false;
    X86::native_recovery::unwind_return_pc = &unwind_lookup;
    return true;
}

bool prepare_pc_memory() {
    if (!initialize()) return false;
#if defined(PC_PARA_VIEWS)
    // FS is the host thread's TLS
    X86::host_fs_base = false;
    const char *zero = test_env("PARA_ZERO");
    X86::host_zero_base_available = !(zero && !std::strcmp(zero, "0")) && claim_low_va();
#endif
    return prepare_vm() && X86::native_code::select_allocator(code_memory::allocator()) &&
        X86::host_mmu::prepare_resident_layout(&reserve_window);
}

bool install_pc_memory() {
    if (!initialized() && !prepare_vm()) return false;
    if (state.alias_pool) munmap(state.alias_pool, alias_bytes * alias_capacity);
    state = adapter{};
    state.alias_pool = static_cast<uint8_t *>(mmap(nullptr, alias_bytes * alias_capacity, PROT_READ | PROT_WRITE,
                                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (state.alias_pool == mmap_failed) { state.alias_pool = nullptr; return false; }
    if (!add_memory(state.alias_pool, alias_bytes * alias_capacity, true)) return false;
    for (size_t n = 0; n < alias_capacity; n++) state.free_slots[n] = static_cast<uint16_t>(n);
    state.free_count = alias_capacity;
    if (!set_fault_handler(&state, &fault)) return false;
#if EMUSYNE_HAS_CORE(xbox)
    XBOX::APU::DSP::JIT::install_window_backend({
        [] { return resident(); },
        [](size_t bytes, void *at) -> void * {
            void *reserved = reserve_window_at(bytes, at);
            if (reserved == MAP_FAILED || !unmap_memory(reinterpret_cast<uint64_t>(reserved), bytes)) return nullptr;
            return reserved;
        },
        [](uint64_t va, const void *backing, size_t bytes) { return map_memory(va, backing, bytes, true); },
        [](uint64_t va, size_t bytes) { return unmap_memory(va, bytes); }});
#endif
    const X86::host_mmu::mapping_backend mappings{&state, &backing, &window, &map, &protect, &unmap, &commit_backing};
    const bool installed = X86::host_mmu::install_mapping_backend(mappings);
    X86::native_recovery::divide_error_ready = installed;
    X86::native_recovery::alignment_error_ready = installed;
    const char *fp_errors = test_env("PARA_FP_ERRORS");
    X86::host_fp_errors = installed && !(fp_errors && !std::strcmp(fp_errors, "0"));
    if (std::getenv("PARA_REAL_TS_DEBUG")) std::thread(real_ts_debug_thread).detach(); // TEMP
    return installed;
}

#if EMUSYNE_HAS_CORE(pc)
bool register_pc_media(PC::core &) { return true; }
#endif
bool register_xbox_media(XBOX::core &) {
    if (!ram_backing || ram_write_log_attached) return true;
    const char *setting = test_env("EMUSYNE_RAM_WRITE_LOG");
    if ((setting && std::atoi(setting) == 0) || !log_writes(ram_backing, ram_backing_bytes)) return true;
    jsm::g_ram_write_log.attach(static_cast<const uint8_t *>(ram_backing), ram_backing_bytes,
        {nullptr, [](void *, uint64_t *bits, size_t pages, bool *all) { return fetch_writes(bits, pages, all); },
         [](void *, const uint64_t *bits, size_t pages) { return rearm_writes(bits, pages); }});
    ram_write_log_attached = true;
    std::fprintf(stderr, "[kvm] RAM write log on: %zu MB\n", ram_backing_bytes >> 20);
    return true;
}

namespace {
XBOX::core *dynamic_xbox{};
fault_context rep_stop_pending{};
uint64_t rep_stops{};
[[noreturn]] void rep_stop_continuation(XBOX::core *xbox) {
    fault_context saved = rep_stop_pending;
    uint64_t xmm_low[16];
    for (size_t n = 0; n < 16; ++n)
        std::memcpy(&xmm_low[n], saved.fxsave.data() + 160 + 16 * n, sizeof(uint64_t));
    xbox->cpu.native_rep_stop(saved.gpr.data(), saved.pc, xmm_low, &saved.flags, saved.fxsave.data());
}

uint64_t xbox_dynamic_timer(void *opaque, uint64_t pc, uint64_t counter, const timer_registers &registers) {
    auto *xbox = static_cast<XBOX::core *>(opaque);
    const bool generated = code_memory::contains(pc, 4);
    const bool guest = generated && registers.context && xbox->cpu.native_guest_code(pc);
    const uint64_t next = xbox->dynamic_timer_interrupt(pc, counter, generated, registers, guest);
    if (next && xbox->dynamic.timer_stop && generated && registers.context && xbox->cpu.native_rep_stop_site(pc)) {
        fault_context &context = *registers.context;
        rep_stop_pending = context;
        context.flags &= ~(uint64_t{1} << 10);
        context.use_c_floating_point();
        context.gpr[rdi] = reinterpret_cast<uint64_t>(xbox);
        context.resume_ts(false);
        context.pc = reinterpret_cast<uint64_t>(&rep_stop_continuation);
        context.gpr[rsp] = ((context.gpr[rsp] - red_zone_bytes - 48) & ~uint64_t{15}) - 8;
        rep_stops++;
        return 0;
    }
    return next;
}

uint64_t xbox_renderer_wake(void *opaque, uint64_t pc, uint64_t counter, const timer_registers &registers) {
    auto *xbox = static_cast<XBOX::core *>(opaque);
    const bool guest = code_memory::contains(pc, 4) && registers.context && xbox->cpu.native_guest_code(pc);
    if (!xbox->dynamic_renderer_woke(guest)) return 0;
    return xbox_dynamic_timer(opaque, pc, counter, registers);
}

bool xbox_dynamic_checkpoint(void *opaque, uint64_t address, fault_context &context) {
    auto *xbox = static_cast<XBOX::core *>(opaque);
    const auto offset = static_cast<u32>(address - reinterpret_cast<uint64_t>(xbox->checkpoint_page()));
    if (offset == X86::dynamic_exit_checkpoint_offset) {
        // mov [r15-40],r13; jmp rel32
        const auto *code = reinterpret_cast<const uint8_t *>(context.pc);
        if (code[0] != 0x4d || code[1] != 0x89 || code[2] != 0x6f || code[3] != 0xd8 || code[4] != 0xe9) return false;
        xbox->dynamic.checkpoints++;
        context.pc += 9;
    } else xbox->dynamic_checkpoint(offset, context.pc, context.gpr.data());
    unprotect_checkpoint();
    return true;
}
}

bool install_xbox_dynamic(XBOX::core *xbox) {
    if (!xbox) return false;
    u8 *const page = xbox->checkpoint_page();
    const char *failed = !page                                       ? "the CPU has no adjacent checkpoint page"
        : !set_checkpoint_page(page, &xbox_dynamic_checkpoint, xbox) ? "the checkpoint page is misaligned"
        : !set_resident_timer_handler(&xbox_dynamic_timer, xbox)     ? "no resident service timer"
        : !set_resident_wake_handler(&xbox_renderer_wake, xbox)      ? "no resident wake"
        : !guest_counter_frequency()                                 ? "no counter frequency" : nullptr;
    if (failed) {
        std::fprintf(stderr, "[kvm-apic] cannot install the Xbox's dynamic timing: %s\n", failed);
        return false;
    }
    const uint64_t hz = guest_counter_frequency();
    auto &host = xbox->dynamic.host;
    host.counter = &guest_counter;
    host.counter_hz = hz;
    host.arm = &resident_schedule_service_timer;
    host.disarm = &resident_unschedule_service_timer;
    host.wait_until = &resident_wait_until;
    host.halt_until_event = &resident_halt_until_event;
    host.unprotect_checkpoint = &unprotect_checkpoint;
    host.watchdog_ticks = std::max<uint64_t>(1, hz / 50'000);
    host.hold_spin_ticks = hz * 150 / 1'000'000;
    host.lazy_unschedule = true;
    const char *wake = test_env("XBOX_RENDERER_WAKE");
    host.wake = wake && !std::strcmp(wake, "0") ? nullptr : &request_resident_wake;
    dynamic_xbox = xbox;
    xbox->set_apu_thread_host([](const volatile u64 *word, u64 seen, u32 us) { host_wait_for_change(word, seen, us); },
                              nullptr, &resident_nap);
    xbox->dynamic_host_ready = true;
    xbox->start_apu_thread();
    return true;
}
#if EMUSYNE_HAS_CORE(pc)
namespace {
PC::core *dynamic_pc{};
uint64_t dynamic_timer(void *opaque, uint64_t pc, uint64_t counter, const timer_registers &registers) {
    auto *core = static_cast<PC::core *>(opaque);
    return core->dynamic_timer_interrupt(pc, counter, code_memory::contains(pc, 4), registers);
}

bool dynamic_checkpoint(void *opaque, uint64_t address, fault_context &context) {
    auto *core = static_cast<PC::core *>(opaque);
    const auto page = reinterpret_cast<uint64_t>(core->cpu.checkpoint_page());
    core->dynamic_service.checkpoints++;
    const auto offset = static_cast<u32>(address - page);
    const auto *code = reinterpret_cast<const uint8_t *>(context.pc);
    if (offset == X86::dynamic_exit_checkpoint_offset) {
        // mov [r15-40],r13; jmp rel32
        if (code[0] != 0x4d || code[1] != 0x89 || code[2] != 0x6f || code[3] != 0xd8 || code[4] != 0xe9) return false;
        context.pc += 9;
    } else {
        core->cpu.visit([&](auto &cpu) { cpu.dynamic_checkpoint(offset, context.pc, context.gpr.data()); });
    }
    unprotect_checkpoint();
    return true;
}
}

bool install_pc_dynamic(PC::core *pc) {
    if (!pc) return false;
    u8 *const page = pc->cpu.checkpoint_page();
    const char *failed = !page                                ? "the selected core has no adjacent checkpoint page"
        : !set_checkpoint_page(page, &dynamic_checkpoint, pc) ? "the checkpoint page is misaligned"
        : !set_timer_handler(&dynamic_timer, pc)              ? "the service timer did not start"
        : !guest_counter_frequency()                          ? "no counter frequency" : nullptr;
    if (failed) {
        std::fprintf(stderr, "[kvm-hybrid] cannot install dynamic timing: %s (page %p)\n", failed, static_cast<void *>(page));
        return false;
    }
    const uint64_t hz = guest_counter_frequency();
    auto &host = pc->clock.host;
    host.counter = &guest_counter;
    host.counter_hz = hz;
    host.arm = &schedule_service_timer;
    host.disarm = &unschedule_service_timer;
    host.wait_until = &wait_until;
    host.unprotect_checkpoint = &unprotect_checkpoint;
    host.watchdog_ticks = std::max<uint64_t>(1, hz / 50'000);
    host.hold_spin_ticks = hz * 150 / 1'000'000;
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
        const auto t = get_resident_timer_stats();
        const auto e = get_exit_stats();
        std::fprintf(stderr, "[kvm-apic] paravirtual EOI skips=%llu; arms from idle=%llu later=%llu earlier=%llu\n",
                     (unsigned long long)t.pv_eoi_skips, (unsigned long long)t.arms_from_idle,
                     (unsigned long long)t.arms_later, (unsigned long long)t.arms_earlier);
        std::fprintf(stderr, "[kvm] real TS: #NM from C %llu, from para's code %llu, of them para's own scratch %llu\n", (unsigned long long)nm_from_c, (unsigned long long)nm_from_para, (unsigned long long)nm_own); // TEMP
        std::fprintf(stderr, "[kvm-apic] interrupts=%llu arms=%llu (already armed %llu) waits=%llu halts=%llu naps=%llu "
                             "checkpoint arms=%llu hits=%llu refused=%llu rep-stops=%llu wakes=%llu/%llu\n",
                     (unsigned long long)t.interrupts, (unsigned long long)t.arms, (unsigned long long)t.same_arms,
                     (unsigned long long)t.waits, (unsigned long long)t.halts, (unsigned long long)t.naps,
                     (unsigned long long)t.checkpoint_arms, (unsigned long long)t.checkpoint_hits,
                     (unsigned long long)t.refused_checkpoints, (unsigned long long)rep_stops,
                     (unsigned long long)t.wakes, (unsigned long long)t.wakes_requested);
        std::fprintf(stderr, "[kvm] user-space exits=%llu: forwarded syscalls=%llu host services=%llu fills=%llu\n",
                     (unsigned long long)e.exits, (unsigned long long)e.forwarded_syscalls,
                     (unsigned long long)e.host_services, (unsigned long long)e.fills);
        if (const auto w = get_write_log_stats(); w.host_marks || w.host_all_marks)
            std::fprintf(stderr, "[kvm] RAM write log: host-side writes marked by forwarded calls=%llu, whole RAM=%llu\n",
                         (unsigned long long)w.host_marks, (unsigned long long)w.host_all_marks);
        uint64_t counts[512]{};
        count_syscalls_by_number(counts, 512);
        std::fprintf(stderr, "[kvm] forwarded syscalls by number:");
        for (int shown = 0; shown < 12; ++shown) {
            size_t best = 0;
            for (size_t n = 1; n < 512; ++n) if (counts[n] > counts[best]) best = n;
            if (!counts[best]) break;
            std::fprintf(stderr, " %zu=%llu", best, (unsigned long long)counts[best]);
            counts[best] = 0;
        }
        std::fputc('\n', stderr);
        dynamic_xbox = nullptr;
    }
#if EMUSYNE_HAS_CORE(pc)
    if (dynamic_pc) {
        dynamic_pc->cpu.visit([](auto &cpu) {
            std::fprintf(stderr, "[kvm-hybrid] slices ended by the CPU's own poll=%llu (breaks requested from helper cells=%llu)\n",
                         static_cast<unsigned long long>(cpu.dynamic_poll_stops),
                         static_cast<unsigned long long>(cpu.dynamic_poll_native_breaks));
        });
        dynamic_pc = nullptr;
    }
#endif
    set_timer_handler(nullptr, nullptr);
    set_resident_timer_handler(nullptr, nullptr);
    set_resident_wake_handler(nullptr, nullptr);
    set_checkpoint_page(nullptr, nullptr, nullptr);
    X86::native_recovery::divide_error_ready = false;
    X86::native_recovery::alignment_error_ready = false;
    X86::host_mmu::remove_mapping_backend();
}
} // namespace kvm
