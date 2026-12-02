#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "../resident/host_service_ids.h"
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
#include "x86_resident_timing.h"
#include "component/cpu/x86/native/common/code_allocator.h"
#include "component/cpu/x86/host_mmu/win32.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include "helpers/console_diagnostics.h"
#include "helpers/ram_write_log.h"
#include <algorithm>
#include <array>
#include <span>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "helpers/test_env.h"

// The x86 board is x86_board.inc (its x86-64 section); this file is WHP's own part of it.
namespace whp {
bool install_unwind_service();
bool prepare_vm();
namespace {
namespace host = ::whp;
#define X86_BOARD_TAG "[whp-pc]"
#define X86_BOARD_APIC "[whp-apic]"
#define X86_BOARD_HYBRID "[whp-hybrid]"

struct backing_commit_request { void *address; size_t bytes; };
constexpr unsigned backing_commit_service = host_memory::service_id::backing_commit;
int host_commit_backing(void *, void *request) noexcept {
    const auto &r = *static_cast<backing_commit_request *>(request);
    return X86::host_mmu::win32::commit(r.address, r.bytes);
}

int commit_backing(void *, void *address, size_t bytes) {
    backing_commit_request request{address, bytes};
    return resident() ? call_host_service(backing_commit_service, &request)
                      : host_commit_backing(nullptr, &request);
}

uint8_t *allocate_alias_pool() {
    return static_cast<uint8_t *>(VirtualAlloc(nullptr, el1::x86_resident::alias_bytes * el1::x86_resident::alias_capacity,
        MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
}
void release_alias_pool(uint8_t *pool) { VirtualFree(pool, 0, MEM_RELEASE); }
void after_dsp_window() {
    if (!set_shared_pages_out(X86::host_zero_base))
        std::fprintf(stderr, "[whp] the host's shared pages could not leave the VM: the guest's pages"
                             " at 7ffe0000 and 7ffe8000 read the host's\n");
}
void after_install() {}

void guard_fpu(XBOX::core *xbox) {
    if (u8 *const guard = xbox->fpu_guard_page()) {
        const bool guarded = set_fpu_guard_page(guard) && xbox->cpu.configure_fpu_guard(guard, &protect_fpu_guard);
        if (console_diagnostics)
            std::fprintf(stderr, guarded ? "[whp] FPU guard page: CR0.TS and EM by write protection\n"
                                         : "[whp] no FPU guard page: para mirrors CR0.TS\n");
    }
}
#if EMUSYNE_HAS_CORE(pc)
void guard_fpu(PC::core *pc) {
    if (u8 *const guard = pc->cpu.fpu_guard_page()) {
        const bool guarded = set_fpu_guard_page(guard) &&
            pc->cpu.visit([&](auto &cpu) { return cpu.configure_fpu_guard(guard, &protect_fpu_guard); });
        if (console_diagnostics)
            std::fprintf(stderr, guarded ? "[whp] FPU guard page: CR0.TS and EM by write protection\n"
                                         : "[whp] no FPU guard page: para mirrors CR0.TS\n");
    }
}
#endif

int host_reserve(void *, void *request) noexcept {
    auto &r = *static_cast<el1::x86_resident::reserve_request *>(request);
    r.result = VirtualAlloc(r.at, r.bytes, MEM_RESERVE, PAGE_NOACCESS);
    if (r.result && r.at && r.result != r.at) { VirtualFree(r.result, 0, MEM_RELEASE); r.result = nullptr; }
    return r.result ? 0 : -1;
}

bool board_diagnostics() { return console_diagnostics; }
[[noreturn, gnu::always_inline]] inline void resume_fault(const fault_context *context) { whp_resume_fault_context(context); }
// Stops the VM: the run loop reports a fault no one claimed.
[[noreturn]] inline void fault_fatal(fault_context &) {
    asm volatile("outb %%al, $0xEA; ud2" ::: "memory");
    __builtin_unreachable();
}
constexpr bool fpu_guard_faults = true;
inline void note_nm_from_c() {}
inline void note_nm_from_para() {}
inline void note_nm_own(uint64_t) {}
}

#include "x86_board.inc"

namespace {
uint64_t ram_write_log_entries{};

void report_xbox_timing() {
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
    resume_in_c(context, &s, &cpu_fault_continuation);
    return true;
}
}

bool install_cpu_faults(cpu_fault_handler handler, void *opaque) {
    if (!handler) return false;
    cpu_faults.handler = handler;
    cpu_faults.opaque = opaque;
    return set_fault_handler(&cpu_faults, &cpu_fault);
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
} // namespace whp
