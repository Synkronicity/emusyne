// Code-page write contract through the production Windows PC backend (WHP resident faults).
// Each case first runs its exact bytes with a data-only destination, so the rewrite happens in a
// warm native block rather than a first-use CI invocation. Expected results are architectural:
// a store which rewrites a later instruction of the executing block is seen by that instruction.
#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <thread>

namespace {
void put32(PC::core &pc, u32 a, u32 v) { std::memcpy(pc.ram_at(a), &v, 4); }
u32 get32(PC::core &pc, u32 a) { u32 v; std::memcpy(&v, pc.ram_at(a), 4); return v; }

constexpr u32 data = 0x40000;
// MOV [EDI],BL rewrites the immediate of the MOV AL that follows it.
constexpr u32 mov_entry = 0x30000, mov_immediate = 0x30003;
const u8 mov_code[]{0x88, 0x1f, 0xb0, 0x11, 0x90, 0x90, 0xeb, 0xfe};
// FLD1; FSTP dword [EDI] rewrites the imm32 of the MOV EAX that follows it (x87 store, pop).
constexpr u32 fstp_entry = 0x32000, fstp_immediate = 0x32005;
const u8 fstp_code[]{0xd9, 0xe8, 0xd9, 0x1f, 0xb8, 0x11, 0x11, 0x11, 0x11, 0x90, 0xeb, 0xfe};
// FNINIT once: masked x87 exceptions, which host x87 admission requires.
constexpr u32 fninit_entry = 0x36000;
const u8 fninit_code[]{0xdb, 0xe3, 0xeb, 0xfe};
// A code page no executing block sources: its first store releases it.
constexpr u32 inactive_entry = 0x34000;
const u8 inactive_code[]{0xbd, 0x22, 0x22, 0x22, 0x22, 0xeb, 0xfe};
// MOV ECX,256; REP STOSB: a string store, which stays raw and faults for every element it puts
// on a code page.
constexpr u32 string_entry = 0x3a000;
const u8 string_code[]{0xb9, 0x00, 0x01, 0x00, 0x00, 0xf3, 0xaa, 0xeb, 0xfe};
// A second code page no executing block sources, rewritten unchanged by the string store.
constexpr u32 rewritten_entry = 0x38000, rewritten_data = 0x38100;
const u8 rewritten_code[]{0xbd, 0x33, 0x33, 0x33, 0x33, 0xeb, 0xfe};

struct smc_context { PC::core *board; u32 checks{}, failures{}; };

int smc_payload(void *ptr) {
    auto &t = *static_cast<smc_context *>(ptr);
    auto &b = *t.board;
    auto &cpu = b.cpu.pentium.cpu_p3;
    const auto initial = cpu.regs;
    const auto check = [&](bool good, const char *name) {
        ++t.checks;
        if (!good) {
            ++t.failures;
            std::printf("SMC %s eip=%08x eax=%08x ebp=%08x edi=%08x FAIL\n", name, cpu.regs.EIP,
                        cpu.regs.EAX, cpu.regs.EBP, cpu.regs.EDI);
        }
        return good;
    };
    const auto run = [&](u32 entry, u32 edi, u32 ebx = 0x77) {
        cpu.regs = initial;
        cpu.regs.EIP = entry;
        cpu.regs.EDI = edi;
        cpu.regs.EBX = ebx;
        cpu.regs.EAX = 0;
        cpu.regs.EBP = 0;
        cpu.native_mask_refresh();
        b.scheduler.only_add_abs_w_tag(b.clock.master_cycles + 200'000, 0, nullptr,
            [](void *, u64, u64, u32) {}, nullptr, 9);
        b.scheduler.run_til_tag<false, scheduler_execution::bus_cpu_split>(9);
        if (std::getenv("SMC_TRACE"))
            std::printf("run entry=%08x edi=%08x -> eip=%08x eax=%08x halted=%u shutdown=%u\n",
                        entry, edi, cpu.regs.EIP, cpu.regs.EAX, cpu.halted, cpu.shutdown);
        return !cpu.halted && !cpu.shutdown;
    };
    const auto warm = [&](u32 entry, u32 edi) {
        for (int n = 0; n < 4; ++n)
            if (!run(entry, edi)) return false;
        return true;
    };
    const auto handoffs = [&] { return cpu.native_checked_write_bails; };
    if (!check(run(fninit_entry, data), "fninit")) return 1;

    // A store onto the next instruction of the executing block: that instruction sees it, the
    // rewrite never leaves generated code for CI, and the block afterwards runs the new bytes.
    for (const bool x87 : {false, true}) {
        const u32 entry = x87 ? fstp_entry : mov_entry;
        const u32 immediate = x87 ? fstp_immediate : mov_immediate;
        const u32 before = x87 ? 0x11111111u : 0x11u, after = x87 ? 0x3f800000u : 0x77u;
        const u32 mask = x87 ? 0xffffffffu : 0xffu;
        const char *name = x87 ? "fstp" : "mov";
        if (!check(warm(entry, data) && (cpu.regs.EAX & mask) == before, name)) return 1;
        const u64 native_before = cpu.native_debug().entries_native;
        const u64 handoffs_before = handoffs();
        const bool ran = run(entry, immediate);
        const u32 written = x87 ? get32(b, immediate) : b.ram_at(immediate)[0];
        char label[64];
        std::snprintf(label, sizeof label, "%s rewrites its successor", name);
        if (!check(ran && (cpu.regs.EAX & mask) == after && written == after, label)) return 1;
        std::snprintf(label, sizeof label, "%s rewrite stays native", name);
        if (!check(cpu.native_debug().entries_native > native_before &&
                   handoffs() == handoffs_before, label)) return 1;
        std::snprintf(label, sizeof label, "%s runs the new code", name);
        if (!check(run(entry, data) && (cpu.regs.EAX & mask) == after, label)) return 1;
    }

    // A store beside decoded code on the same page commits and keeps the code intact. It also
    // promotes its cell to a checked store, which must still see decoded bytes: an unchanged
    // store onto the code changes nothing, and a changed one is seen by the next instruction.
    {
        const u64 handoffs_before = handoffs();
        put32(b, mov_entry + 0x800, 0);
        const bool ran = run(mov_entry, mov_entry + 0x800, 0x55);
        if (!check(ran && b.ram_at(mov_entry + 0x800)[0] == 0x55 && (cpu.regs.EAX & 0xff) == 0x77 &&
                   handoffs() == handoffs_before, "store beside code")) return 1;
        if (!check(warm(mov_entry, data), "promoted warm")) return 1;
        if (!check(run(mov_entry, mov_immediate, 0x77) && b.ram_at(mov_immediate)[0] == 0x77 &&
                   (cpu.regs.EAX & 0xff) == 0x77, "promoted unchanged store")) return 1;
        if (!check(run(mov_entry, mov_immediate, 0x99) && b.ram_at(mov_immediate)[0] == 0x99 &&
                   (cpu.regs.EAX & 0xff) == 0x99, "promoted store onto code")) return 1;
        if (!check(run(mov_entry, data) && (cpu.regs.EAX & 0xff) == 0x99 &&
                   handoffs() == handoffs_before, "promoted store's new code")) return 1;
    }

    // A store into a code page no executing block sources releases it; its code still runs the
    // new bytes afterwards.
    {
        if (!check(warm(inactive_entry, data) && cpu.regs.EBP == 0x22222222u, "inactive warm"))
            return 1;
        const u64 handoffs_before = handoffs();
        // The MOV block (another page) writes 0x77 into the MOV EBP immediate's low byte.
        const bool ran = run(mov_entry, inactive_entry + 1, 0x77);
        if (!check(ran && b.ram_at(inactive_entry + 1)[0] == 0x77 &&
                   handoffs() == handoffs_before, "inactive page store")) return 1;
        if (!check(run(inactive_entry, data) && cpu.regs.EBP == 0x22222277u,
                   "inactive page runs the new code")) return 1;
    }

    // String stores which keep rewriting a code page no executing block sources, unchanged,
    // release it after a run of them instead of faulting for every element. Its code still runs,
    // and a later store onto it is still seen.
    {
        if (!check(warm(string_entry, data) && warm(rewritten_entry, data) &&
                   cpu.regs.EBP == 0x33333333u, "string warm")) return 1;
        const u64 releases_before =
            X86::host_mmu::fault_outcome_count(X86::host_mmu::fault_outcome::code_string_release);
        const bool ran = run(string_entry, rewritten_data);
        bool zero = true;
        for (u32 n = 0; n < 256; ++n) zero &= b.ram_at(rewritten_data + n)[0] == 0;
        if (!check(ran && cpu.regs.ECX == 0 && cpu.regs.EDI == rewritten_data + 256 && zero &&
                   std::memcmp(b.ram_at(rewritten_entry), rewritten_code, sizeof rewritten_code) == 0,
                   "unchanged string stores")) return 1;
        if (!check(X86::host_mmu::fault_outcome_count(X86::host_mmu::fault_outcome::code_string_release) >
                   releases_before, "string stores release the page")) return 1;
        if (!check(run(rewritten_entry, data) && cpu.regs.EBP == 0x33333333u,
                   "released page runs its code")) return 1;
        if (!check(run(mov_entry, rewritten_entry + 1, 0x44) && run(rewritten_entry, data) &&
                   cpu.regs.EBP == 0x33333344u, "released page sees a later store")) return 1;
        // Its code ran and re-protected it: the next string stores release it at the first, not
        // after another run, and the stores and its code stay exact.
        const u64 early_before =
            X86::host_mmu::fault_outcome_count(X86::host_mmu::fault_outcome::code_string_early);
        const u64 runs_before =
            X86::host_mmu::fault_outcome_count(X86::host_mmu::fault_outcome::code_string_release);
        const bool again = run(string_entry, rewritten_data);
        zero = true;
        for (u32 n = 0; n < 256; ++n) zero &= b.ram_at(rewritten_data + n)[0] == 0;
        if (!check(again && cpu.regs.ECX == 0 && cpu.regs.EDI == rewritten_data + 256 && zero,
                   "remembered string stores")) return 1;
        if (!check(X86::host_mmu::fault_outcome_count(X86::host_mmu::fault_outcome::code_string_early) >
                       early_before &&
                   X86::host_mmu::fault_outcome_count(X86::host_mmu::fault_outcome::code_string_release) ==
                       runs_before, "a released page goes at its next string store")) return 1;
        if (!check(run(rewritten_entry, data) && cpu.regs.EBP == 0x33333344u,
                   "remembered page runs its code")) return 1;
    }
    return 0;
}

int run() {
    system_config config{};
    // Compile at the first entry, on this thread: the native checks need fixed adoption points.
    config.pc_execution.native = true;
    config.pc_execution.asynchronous = false;
    config.pc_execution.hot_threshold = 0;
    config.pc_cpu = static_cast<i32>(PC::cpu_kind::pentium3);
    config.pc_bios = 1;
    config.pc_ram_mb = 16;
    config.pc_cpu_mhz = 200;
    auto *machine = new PC::core(config);
    auto &pc = *machine;
    auto &cpu = pc.cpu.pentium.cpu_p3;
    pc.reset();
    pc.scheduler.run.func[1] = pc.scheduler.run.func[0];
    if (!pc.host_mmu_enabled || !el1::install_pc_memory()) return 4;
    // Identity-map the first 4 MiB.
    put32(pc, 0x1000, 0x2007);
    for (u32 n = 0; n < 1024; ++n) put32(pc, 0x2000 + n * 4, (n << 12) | 0x67);
    std::memcpy(pc.ram_at(mov_entry), mov_code, sizeof mov_code);
    std::memcpy(pc.ram_at(fstp_entry), fstp_code, sizeof fstp_code);
    std::memcpy(pc.ram_at(inactive_entry), inactive_code, sizeof inactive_code);
    std::memcpy(pc.ram_at(string_entry), string_code, sizeof string_code);
    std::memcpy(pc.ram_at(rewritten_entry), rewritten_code, sizeof rewritten_code);
    std::memcpy(pc.ram_at(fninit_entry), fninit_code, sizeof fninit_code);
    cpu.regs = X86::REGS{};
    cpu.regs.F.unpack(2);
    cpu.regs.ESP = 0x18000;
    cpu.regs.CR3 = 0x1000;
    cpu.regs.CR0 = 0x80000001;
    cpu.regs.CR4 = 0x600;
    cpu.regs.CS = 8;
    cpu.regs.SS = cpu.regs.DS = cpu.regs.ES = cpu.regs.FS = cpu.regs.GS = 0x10;
    for (auto &d : cpu.segd) {
        d.base = 0;
        d.limit = 0xffffffff;
        d.db = d.wr = d.valid = d.flat = d.flat_write = true;
        d.pl = 0;
    }
    cpu.set_x87_mode(X87::core::DIRECT_HARDWARE);
    cpu.native_mask_refresh();
    X86::host_mmu::flush();
    smc_context context{&pc};
    const int result = el1::enter(smc_payload, &context);
    std::printf("WHP SMC checks=%u failures=%u native=%llu result=%d %s\n", context.checks,
                context.failures,
                static_cast<unsigned long long>(cpu.native_debug().entries_native), result,
                !result && !context.failures ? "PASS" : "FAIL");
    int status = result || context.failures ? 1 : 0;
    if (!el1::shutdown()) status = 1;
    el1::remove_pc_memory();
    delete machine;
    return status;
}
} // namespace

int main() {
    _putenv_s("PC_CI_PARA", "1");
    _putenv_s("PC_CI_PARA_STATS", "1");
    _putenv_s("PC_HOST_MMU", "1");
    if (!el1::prepare_pc_memory()) return 3;
    int result = 1;
    std::thread worker([&] { result = run(); });
    worker.join();
    return result;
}
