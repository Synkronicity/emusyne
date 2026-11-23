#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#ifdef interface
#undef interface
#endif
#include "component/cpu/x86/host_mmu/backend.h"
#include "pc_whp.h"
#include "emusyne_build_config.h"
#include "component/cpu/x86/native/common/recovery_exception.h"
#include "system/pc/pc_bus.h"
#include "system/xbox/xbox_bus.h"
#include "component/cpu/dsp56300/jit.h"
#include "whp_runtime.h"
#include "whp_code_memory.h"
#include "x86_resident.h"
#include "component/cpu/x86/native/common/code_allocator.h"
#include "component/cpu/x86/host_mmu/win32.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include "helpers/console_diagnostics.h"
#include "helpers/ram_write_log.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "helpers/test_env.h"

namespace whp {
bool install_unwind_service();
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
void *ram_backing{};
size_t ram_backing_bytes{};
bool ram_write_log_attached{};
uint64_t ram_write_log_entries{};

struct reserve_request { size_t bytes; void *result; void *at{}; };
constexpr unsigned reserve_service = 15;
int host_reserve(void *, void *request) noexcept {
    auto &r = *static_cast<reserve_request *>(request);
    r.result = VirtualAlloc(r.at, r.bytes, MEM_RESERVE, PAGE_NOACCESS);
    if (r.result && r.at && r.result != r.at) { VirtualFree(r.result, 0, MEM_RELEASE); r.result = nullptr; }
    return r.result ? 0 : -1;
}

void *reserve_window_at(size_t bytes, void *at) {
    reserve_request request{bytes, nullptr, at};
    if (resident()) {
        if (call_host_service(reserve_service, &request)) return MAP_FAILED;
    } else if (host_reserve(nullptr, &request)) return MAP_FAILED;
    return request.result;
}

void *reserve_window(size_t bytes) { return reserve_window_at(bytes, nullptr); }

struct backing_commit_request { void *address; size_t bytes; };
constexpr unsigned backing_commit_service = 21;
int host_commit_backing(void *, void *request) noexcept {
    const auto &r = *static_cast<backing_commit_request *>(request);
    return X86::host_mmu::win32::commit(r.address, r.bytes);
}

int commit_backing(void *, void *address, size_t bytes) {
    backing_commit_request request{address, bytes};
    return resident() ? call_host_service(backing_commit_service, &request)
                      : host_commit_backing(nullptr, &request);
}

bool backing(void *opaque, int fd, uint64_t offset, void *address, size_t bytes) {
    auto &s = *static_cast<adapter *>(opaque);
    if (!add_memory(address, bytes, true)) {
        std::fprintf(stderr, "[whp-pc] cannot register backing %p + %zu (fd=%d offset=%llu)\n",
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
    std::fprintf(stderr, "[whp-pc] cannot register window %p + %zu\n", address, bytes);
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
    return protect_memory(reinterpret_cast<uint64_t>(address), bytes,
                                    prot & PROT_READ, prot & PROT_WRITE) ? 0 : -1;
}

void *map(void *opaque, void *pointer, size_t bytes, int prot, int flags,
           int fd, uint64_t offset) {
    auto &s = *static_cast<adapter *>(opaque);
    const auto address = reinterpret_cast<uint64_t>(pointer);
    if (!(flags & MAP_FIXED)) {
        if (pointer || fd >= 0 || prot != PROT_NONE) return MAP_FAILED;
        void *reserved = reserve_window(bytes);
        if (reserved == MAP_FAILED) return reserved;
        if (!unmap_memory(reinterpret_cast<uint64_t>(reserved), bytes)) {
            std::fprintf(stderr, "[whp-pc] unsupported context VA reservation %p + %zu\n",
                         reserved, bytes);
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
            if (!map_memory(address, f.host + (offset - f.offset), bytes,
                                      prot & PROT_WRITE)) return MAP_FAILED;
            release_aliases(s, address, bytes);
            return pointer;
        }
        return MAP_FAILED;
    }
    if (!(flags & MAP_ANON) || bytes != alias_bytes || prot != (PROT_READ | PROT_WRITE))
        return MAP_FAILED;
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

[[noreturn]] void fault_continuation(adapter *s) {
    fault_context saved = s->pending;
    const uint64_t address = s->pending_address;
    // FXSAVE stores each XMM lane at offset 160 with a 16-byte stride.
    uint64_t xmm_low[16];
    for (size_t n = 0; n < 16; ++n)
        std::memcpy(&xmm_low[n], saved.fxsave.data() + 160 + 16 * n, sizeof(uint64_t));
    if (saved.error < 0x10000 && DSP56300::JIT::handle_window_fault(address, saved.gpr.data(), saved.pc))
        whp_resume_fault_context(&saved);
    // #NM, real CR0.TS.
    if (saved.error == fault_context::device_not_available) {
        if (!x86_guest_ts || !code_memory::contains(saved.pc, 4)) {
            saved.resume_ts(false);
            whp_resume_fault_context(&saved);
        }
        (void)X86::host_mmu::handle_resident_device_unavailable(saved.pc, saved.gpr.data(), xmm_low, &saved.flags, saved.fxsave.data());
        saved.flags |= 0x100;
        saved.resume_ts(false);
        whp_resume_fault_context(&saved);
    }
    if (saved.error == fault_context::fpu_guard) {
        (void)X86::host_mmu::handle_resident_device_unavailable(saved.pc, saved.gpr.data(), xmm_low, &saved.flags,
                                                                saved.fxsave.data());
        std::fprintf(stderr, "[whp] FPU guard store at %llx: no guest FPU instruction claims it\n",
                     static_cast<unsigned long long>(saved.pc));
        std::fflush(stderr);
        asm volatile("outb %%al, $0xEA; ud2" ::: "memory");
        __builtin_unreachable();
    }
    // TF in the trapped flags is that step ending.
    const bool stepped = saved.error == fault_context::debug_trap && (saved.flags & 0x100);
    if (stepped) {
        saved.flags &= ~uint64_t{0x100};
        saved.resume_ts(true);
    }
    const bool handled = saved.error == fault_context::divide_error
        ? X86::host_mmu::handle_resident_divide_error(saved.pc, saved.gpr.data(), xmm_low,
                                                   &saved.flags, saved.fxsave.data())
        : saved.error == fault_context::general_protection
        ? X86::host_mmu::handle_resident_alignment_error(saved.pc, saved.gpr.data(), xmm_low,
                                                      &saved.flags, saved.fxsave.data())
        : saved.error == fault_context::debug_trap
        ? stepped | X86::host_mmu::handle_resident_debug_trap(saved.pc, saved.gpr.data(), &saved.pc)
        : saved.error == fault_context::x87_error || saved.error == fault_context::simd_error
        ? X86::host_mmu::handle_resident_fp_error(saved.error == fault_context::x87_error ? 16 : 19, saved.pc,
                                                saved.gpr.data(), xmm_low, &saved.flags, saved.fxsave.data())
        : X86::host_mmu::handle_resident_fault(address, saved.gpr.data(), saved.pc,
                                             xmm_low, &saved.pc, &saved.flags, saved.fxsave.data(),
                                             saved.error);
    const bool page_fault = saved.error < 0x10000;
    const bool zero_view = X86::host_zero_base && address < (uint64_t{64} << 30);
    if (!handled && page_fault && !(saved.error & 1) && !zero_view && fill_memory(address))
        whp_resume_fault_context(&saved);
    if (!handled) {
        asm volatile("outb %%al, $0xEA; ud2" ::: "memory");
        __builtin_unreachable();
    }
    whp_resume_fault_context(&saved);
}

bool fault(void *opaque, fault_context &context) {
    auto &s = *static_cast<adapter *>(opaque);
    s.pending = context;
    s.pending_address = context.address;
    context.flags &= ~(uint64_t{1} << 10 | uint64_t{1} << 8); // DF, and TF
    context.use_c_floating_point();
    context.gpr[rcx] = reinterpret_cast<uint64_t>(&s);
    context.resume_ts(false);
    context.pc = reinterpret_cast<uint64_t>(&fault_continuation);
    // Leave room for a normal Win64 entry and its caller-owned shadow space.
    context.gpr[rsp] = ((context.gpr[rsp] - 48) & ~uint64_t{15}) - 8;
    return true;
}
}

bool prepare_vm() {
    return initialize() && code_memory::initialize() && install_unwind_service() &&
        set_host_service(reserve_service, {nullptr, sizeof(reserve_request), &host_reserve}) &&
        set_host_service(backing_commit_service,
                         {nullptr, sizeof(backing_commit_request), &host_commit_backing});
}

bool prepare_cpu_memory() {
    if (!initialize()) return false;
#if defined(PC_PARA_VIEWS)
    // WRFSBASE where the VP has CR4.FSGSBASE.
    const char *fs = test_env("PARA_FS");
    X86::host_fs_base = fsgsbase() && !(fs && !std::strcmp(fs, "0"));
    const char *zero = test_env("PARA_ZERO");
    X86::host_zero_base_available = !(zero && !std::strcmp(zero, "0")) && claim_low_va();
#endif
    return prepare_vm() && X86::native_code::select_allocator(code_memory::allocator());
}

bool prepare_pc_memory() {
    return prepare_cpu_memory() && X86::host_mmu::prepare_resident_layout(&reserve_window);
}

void *reserve_resident_window(size_t bytes) {
    void *window = reserve_window(bytes);
    if (window == MAP_FAILED || !unmap_memory(reinterpret_cast<uint64_t>(window), bytes)) return nullptr;
    return window;
}

namespace {
struct cpu_continuation {
    cpu_fault_handler handler{};
    void *opaque{};
    fault_context pending{};
} cpu_faults;
[[noreturn]] void cpu_fault_continuation(cpu_continuation *s) {
    fault_context saved = s->pending;
    // #NM, real CR0.TS. With no address: CR2 is not this fault's.
    if (saved.error == fault_context::device_not_available) {
        if (!x86_guest_ts || !code_memory::contains(saved.pc, 4)) {
            saved.resume_ts(false);
            whp_resume_fault_context(&saved);
        }
        (void)s->handler(s->opaque, 0, saved);
        saved.flags |= 0x100;
        saved.resume_ts(false);
        whp_resume_fault_context(&saved);
    }
    if (saved.error == fault_context::fpu_guard) {
        saved.error = fault_context::device_not_available;
        (void)s->handler(s->opaque, 0, saved);
        std::fprintf(stderr, "[whp] FPU guard store at %llx: no guest FPU instruction claims it\n",
                     static_cast<unsigned long long>(saved.pc));
        std::fflush(stderr);
        asm volatile("outb %%al, $0xEA; ud2" ::: "memory");
        __builtin_unreachable();
    }
    // TF in the trapped flags is that step ending.
    if (saved.error == fault_context::debug_trap && (saved.flags & 0x100)) {
        saved.flags &= ~uint64_t{0x100};
        saved.resume_ts(true);
        whp_resume_fault_context(&saved);
    }
    const bool handled = s->handler(s->opaque, saved.address, saved);
    if (!handled && saved.error < 0x10000 && !(saved.error & 1) && fill_memory(saved.address))
        whp_resume_fault_context(&saved);
    if (!handled) {
        asm volatile("outb %%al, $0xEA; ud2" ::: "memory");
        __builtin_unreachable();
    }
    whp_resume_fault_context(&saved);
}

bool cpu_fault(void *opaque, fault_context &context) {
    auto &s = *static_cast<cpu_continuation *>(opaque);
    s.pending = context;
    context.flags &= ~(uint64_t{1} << 10 | uint64_t{1} << 8); // DF, and TF
    context.use_c_floating_point();
    context.gpr[rcx] = reinterpret_cast<uint64_t>(&s);
    context.resume_ts(false);
    context.pc = reinterpret_cast<uint64_t>(&cpu_fault_continuation);
    context.gpr[rsp] = ((context.gpr[rsp] - 48) & ~uint64_t{15}) - 8;
    return true;
}
}

bool install_cpu_faults(cpu_fault_handler handler, void *opaque) {
    if (!handler) return false;
    cpu_faults.handler = handler;
    cpu_faults.opaque = opaque;
    return set_fault_handler(&cpu_faults, &cpu_fault);
}

bool install_pc_memory() {
    if (!initialized() && !prepare_vm()) return false;
    if (state.alias_pool) VirtualFree(state.alias_pool, 0, MEM_RELEASE);
    state = adapter{};
    state.alias_pool = static_cast<uint8_t *>(VirtualAlloc(nullptr, alias_bytes * alias_capacity,
        MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!state.alias_pool ||
        !add_memory(state.alias_pool, alias_bytes * alias_capacity, true)) return false;
    for (size_t n = 0; n < alias_capacity; n++) state.free_slots[n] = static_cast<uint16_t>(n);
    state.free_count = alias_capacity;
    if (!set_fault_handler(&state, &fault)) return false;
    DSP56300::JIT::install_window_backend({
        [] { return resident(); },
        [](size_t bytes, void *at) -> void * {
            void *reserved = reserve_window_at(bytes, at);
            if (reserved == MAP_FAILED || !unmap_memory(reinterpret_cast<uint64_t>(reserved), bytes)) return nullptr;
            return reserved;
        },
        [](uint64_t va, const void *backing, size_t bytes) { return map_memory(va, backing, bytes, true); },
        [](uint64_t va, size_t bytes) { return unmap_memory(va, bytes); }});
    if (!set_shared_pages_out(X86::host_zero_base))
        std::fprintf(stderr, "[whp] the host's shared pages could not leave the VM: the guest's pages"
                             " at 7ffe0000 and 7ffe8000 read the host's\n");
    const X86::host_mmu::mapping_backend mappings{
        &state, &backing, &window, &map, &protect, &unmap, &commit_backing};
    const bool installed = X86::host_mmu::install_mapping_backend(mappings);
    X86::native_recovery::divide_error_ready = installed;
    X86::native_recovery::alignment_error_ready = installed;
    const char *fp_errors = test_env("PARA_FP_ERRORS");
    X86::host_fp_errors = installed && !(fp_errors && !std::strcmp(fp_errors, "0"));
    return installed;
}

namespace {
bool register_media_view(const simplebuf8 &buffer) {
    if (!buffer.is_mapped() || !buffer.sz) return true;
    const auto begin = reinterpret_cast<uintptr_t>(buffer.ptr) & ~uintptr_t{4095};
    const auto end = (reinterpret_cast<uintptr_t>(buffer.ptr) + buffer.sz + 4095) & ~uintptr_t{4095};
    for (auto current = begin; current < end;) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<void *>(current), &info, sizeof(info)) ||
            info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
        const auto next = std::min(end, reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize);
        const auto protection = info.Protect & 0xff;
        const bool writable = protection == PAGE_READWRITE || protection == PAGE_WRITECOPY;
        if (next <= current || !add_memory(reinterpret_cast<void *>(current), next - current, writable)) return false;
        current = next;
    }
    if (console_diagnostics) std::fprintf(stderr, "[whp] registered media %p + %zu bytes\n", buffer.ptr, buffer.sz);
    return true;
}
}

bool register_pc_media(PC::core &pc) {
    return register_media_view(pc.hdd_mapping) && register_media_view(pc.cdrom.disc.data);
}

bool register_xbox_media(XBOX::core &) {
    if (!ram_backing || ram_write_log_attached) return true;
    const char *setting = test_env("EMUSYNE_RAM_WRITE_LOG");
    if (setting && std::atoi(setting) == 0) return true;
    ram_write_log_entries = 0;
    jsm::g_ram_write_log.attach(static_cast<const uint8_t *>(ram_backing), ram_backing_bytes,
        {nullptr,
         [](void *, uint64_t *bits, size_t pages, bool *all) {
             const uint64_t entries = entry_count();
             *all = entries != ram_write_log_entries;
             ram_write_log_entries = entries;
             return X86::host_mmu::write_log_fetch(bits, pages);
         },
         [](void *, const uint64_t *bits, size_t pages) { return X86::host_mmu::write_log_reprotect(bits, pages); }});
    ram_write_log_attached = true;
    if (console_diagnostics) std::fprintf(stderr, "[whp] RAM write log on: %zu MB\n", ram_backing_bytes >> 20);
    return true;
}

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
        if (code[0] != 0x4d || code[1] != 0x89 || code[2] != 0x6f || code[3] != 0xd8 ||
            code[4] != 0xe9) return false;
        context.pc += 9;
    } else {
#if EMUSYNE_HAS_CORE(pc)
        core->cpu.visit([&](auto &cpu) {
            cpu.dynamic_checkpoint(offset, context.pc, context.gpr.data());
        });
#else
        return false;
#endif
    }
    unprotect_checkpoint();
    return true;
}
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
    // A real CPU takes an interrupt inside a REP, between its iterations; the REP resumes at its EIP.
    if (next && xbox->dynamic.timer_stop && generated && registers.context &&
        xbox->cpu.native_rep_stop_site(pc)) {
        fault_context &context = *registers.context;
        rep_stop_pending = context;
        context.flags &= ~(uint64_t{1} << 10);
        context.use_c_floating_point();
        context.gpr[rcx] = reinterpret_cast<uint64_t>(xbox);
        context.resume_ts(false);
        context.pc = reinterpret_cast<uint64_t>(&rep_stop_continuation);
        context.gpr[rsp] = ((context.gpr[rsp] - 48) & ~uint64_t{15}) - 8;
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
        if (code[0] != 0x4d || code[1] != 0x89 || code[2] != 0x6f || code[3] != 0xd8 ||
            code[4] != 0xe9) return false;
        xbox->dynamic.checkpoints++;
        context.pc += 9;
    } else xbox->dynamic_checkpoint(offset, context.pc, context.gpr.data());
    unprotect_checkpoint();
    return true;
}
}

bool install_xbox_dynamic(XBOX::core *xbox) {
    if (!xbox) return false;
    if (u8 *const guard = xbox->fpu_guard_page()) {
        const bool guarded = set_fpu_guard_page(guard) && xbox->cpu.configure_fpu_guard(guard, &protect_fpu_guard);
        if (console_diagnostics)
            std::fprintf(stderr, guarded ? "[whp] FPU guard page: CR0.TS and EM by write protection\n"
                                         : "[whp] no FPU guard page: para mirrors CR0.TS\n");
    }
    u8 *const page = xbox->checkpoint_page();
    const char *failed = !page                                       ? "the CPU has no adjacent checkpoint page"
        : !set_checkpoint_page(page, &xbox_dynamic_checkpoint, xbox) ? "the checkpoint page is misaligned"
        : !set_resident_timer_handler(&xbox_dynamic_timer, xbox)     ? "no resident service timer"
        : !set_resident_wake_handler(&xbox_renderer_wake, xbox)      ? "no resident wake"
        : !guest_counter_frequency()                                 ? "no counter frequency" : nullptr;
    if (failed) {
        std::fprintf(stderr, "[whp-apic] cannot install the Xbox's dynamic timing: %s\n", failed);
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
    // The local APIC's one-shot floor: ~100 us.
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

bool install_pc_dynamic(PC::core *pc) {
    if (!pc) return false;
    if (u8 *const guard = pc->cpu.fpu_guard_page()) {
        const bool guarded = set_fpu_guard_page(guard) &&
            pc->cpu.visit([&](auto &cpu) { return cpu.configure_fpu_guard(guard, &protect_fpu_guard); });
        if (console_diagnostics)
            std::fprintf(stderr, guarded ? "[whp] FPU guard page: CR0.TS and EM by write protection\n"
                                         : "[whp] no FPU guard page: para mirrors CR0.TS\n");
    }
    u8 *const page = pc->cpu.checkpoint_page();
    const char *failed = !page                                ? "the selected core has no adjacent checkpoint page"
        : !set_checkpoint_page(page, &dynamic_checkpoint, pc) ? "the checkpoint page is misaligned"
        : !set_timer_handler(&dynamic_timer, pc)              ? "the service timer did not start"
        : !guest_counter_frequency()                          ? "no counter frequency" : nullptr;
    if (failed) {
        std::fprintf(stderr, "[whp-hybrid] cannot install dynamic timing: %s (page %p)\n",
                     failed, static_cast<void *>(page));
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

void remove_pc_memory() {
    if (ram_write_log_attached) jsm::g_ram_write_log.detach();
    ram_write_log_attached = false;
    ram_backing = nullptr;
    ram_backing_bytes = 0;
    if (dynamic_xbox) {
        const auto t = get_resident_timer_stats();
        if (console_diagnostics)
            std::fprintf(stderr, "[whp-apic] interrupts=%llu arms=%llu (already armed %llu) waits=%llu halts=%llu naps=%llu "
                                 "checkpoint arms=%llu hits=%llu refused=%llu rep-stops=%llu wakes=%llu/%llu\n",
                         (unsigned long long)t.interrupts, (unsigned long long)t.arms,
                         (unsigned long long)t.same_arms, (unsigned long long)t.waits,
                         (unsigned long long)t.halts, (unsigned long long)t.naps, (unsigned long long)t.checkpoint_arms,
                         (unsigned long long)t.checkpoint_hits, (unsigned long long)t.refused_checkpoints,
                         (unsigned long long)rep_stops, (unsigned long long)t.wakes,
                         (unsigned long long)t.wakes_requested);
        dynamic_xbox = nullptr;
    }
    set_resident_timer_handler(nullptr, nullptr);
    set_resident_wake_handler(nullptr, nullptr);
    if (dynamic_pc) {
        if (console_diagnostics) dynamic_pc->cpu.visit([](auto &cpu) {
            std::fprintf(stderr, "[whp-hybrid] slices ended by the CPU's own poll=%llu "
                                 "(breaks requested from helper cells=%llu)\n",
                         static_cast<unsigned long long>(cpu.dynamic_poll_stops),
                         static_cast<unsigned long long>(cpu.dynamic_poll_native_breaks));
        });
        dynamic_pc = nullptr;
    }
    set_timer_handler(nullptr, nullptr);
    set_checkpoint_page(nullptr, nullptr, nullptr);
    X86::native_recovery::divide_error_ready = false;
    X86::native_recovery::alignment_error_ready = false;
    X86::host_mmu::remove_mapping_backend();
}
} // namespace whp
