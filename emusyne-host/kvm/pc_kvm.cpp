#include "emusyne_build_config.h"
#include "../resident/host_service_ids.h"
#include <thread>
#include <vector>
#include <algorithm>
#include <unistd.h>
#include "component/cpu/x86/host_mmu/backend.h"
#include "pc_kvm.h"
#include "component/cpu/x86/native/common/recovery_exception.h"
#include "component/cpu/x86/native/common/recovery_unwind.h"
#include "system/pc/pc_bus.h"
#include "system/xbox/xbox_bus.h"
#include "component/cpu/dsp56300/jit.h"
#include "kvm_runtime.h"
#include "kvm_code_memory.h"
#include "x86_resident.h"
#include "x86_resident_timing.h"
#include "helpers/ram_write_log.h"
#include "sysv_unwind.h"
#include "component/cpu/x86/native/common/code_allocator.h"
#include <algorithm>
#include <array>
#include <span>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/mman.h>
#include "helpers/test_env.h"

// The x86 board is x86_board.inc (its x86-64 section); this file is KVM's own part of it.
namespace kvm {
bool prepare_vm();
namespace {
namespace host = ::kvm;
#define X86_BOARD_TAG "[kvm-pc]"
#define X86_BOARD_APIC "[kvm-apic]"
#define X86_BOARD_HYBRID "[kvm-hybrid]"
void *const mmap_failed = reinterpret_cast<void *>(-1);

// Linux commits a page on its first touch, the VM's included.
int commit_backing(void *, void *, size_t) { return 0; }

uint8_t *allocate_alias_pool() {
    void *pool = mmap(nullptr, el1::x86_resident::alias_bytes * el1::x86_resident::alias_capacity,
                      PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return pool == mmap_failed ? nullptr : static_cast<uint8_t *>(pool);
}
void release_alias_pool(uint8_t *pool) { munmap(pool, el1::x86_resident::alias_bytes * el1::x86_resident::alias_capacity); }
void after_dsp_window() {}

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
void after_install() {
    if (std::getenv("PARA_REAL_TS_DEBUG")) std::thread(real_ts_debug_thread).detach(); // TEMP
}

// The guest's CR0.TS and EM by a write-protected page beside the CPU, as on WHP: the host's CR0.TS
// would cost a CLTS and a MOV to CR0, both serializing, around each checked store while the
// guest's TS is set. TEMP PARA_FPU_GUARD=0 (test builds): the host's CR0.TS.
bool fpu_guard_wanted() {
    const char *setting = test_env("PARA_FPU_GUARD");
    return !(setting && !std::strcmp(setting, "0"));
}
void guard_fpu(XBOX::core *xbox) {
    if (u8 *const guard = xbox->fpu_guard_page(); guard && fpu_guard_wanted()) {
        const bool guarded = set_fpu_guard_page(guard) && xbox->cpu.configure_fpu_guard(guard, &protect_fpu_guard);
        std::fprintf(stderr, guarded ? "[kvm] FPU guard page: CR0.TS and EM by write protection\n"
                                     : "[kvm] no FPU guard page: para mirrors CR0.TS\n");
    }
}
#if EMUSYNE_HAS_CORE(pc)
void guard_fpu(PC::core *pc) {
    if (u8 *const guard = pc->cpu.fpu_guard_page(); guard && fpu_guard_wanted()) {
        const bool guarded = set_fpu_guard_page(guard) &&
            pc->cpu.visit([&](auto &cpu) { return cpu.configure_fpu_guard(guard, &protect_fpu_guard); });
        std::fprintf(stderr, guarded ? "[kvm] FPU guard page: CR0.TS and EM by write protection\n"
                                     : "[kvm] no FPU guard page: para mirrors CR0.TS\n");
    }
}
#endif

int host_reserve(void *, void *request) noexcept {
    auto &r = *static_cast<el1::x86_resident::reserve_request *>(request);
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

bool board_diagnostics() { return true; }
[[noreturn, gnu::always_inline]] inline void resume_fault(const fault_context *context) { resume_fault_context(context); }
// Stops the VM on the saved context's stack (its context part): the run loop reports a fault no one claimed.
[[noreturn]] inline void fault_fatal(fault_context &saved) {
    asm volatile("mov %0, %%rsp; out %%al, $0xEB; ud2" ::"r"(static_cast<host_memory::x86_64_fault_context *>(&saved))
                 : "memory");
    __builtin_unreachable();
}
constexpr bool fpu_guard_faults = true;
inline void note_nm_from_c() { nm_from_c++; } // TEMP
inline void note_nm_from_para() { nm_from_para++; } // TEMP: less nm_own below, the guest's own
[[gnu::always_inline]] inline void note_nm_own(uint64_t pc) {
    nm_own++; // TEMP
    note_nm_site(pc); // TEMP
}
}

#include "x86_board.inc"

namespace {
void report_xbox_timing() {
    const auto t = get_resident_timer_stats();
    const auto e = get_exit_stats();
    std::fprintf(stderr, "[kvm-apic] paravirtual EOI skips=%llu; arms from idle=%llu later=%llu earlier=%llu\n",
                 (unsigned long long)t.pv_eoi_skips, (unsigned long long)t.arms_from_idle,
                 (unsigned long long)t.arms_later, (unsigned long long)t.arms_earlier);
    std::fprintf(stderr, "[kvm] real TS: #NM from C %llu, from para's code %llu, of them para's own scratch %llu\n", (unsigned long long)nm_from_c, (unsigned long long)nm_from_para, (unsigned long long)nm_own); // TEMP
    if (const auto g = get_fpu_guard_stats(); g.protects || g.hits || g.late_opens)
        std::fprintf(stderr, "[kvm] FPU guard: protects=%llu hits=%llu late opens=%llu\n",
                     (unsigned long long)g.protects, (unsigned long long)g.hits, (unsigned long long)g.late_opens);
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
} // namespace kvm
