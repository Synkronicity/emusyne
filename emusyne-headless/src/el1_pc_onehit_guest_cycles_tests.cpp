// Guest-cycle-weighted one-hit census over actual cached CI execution.
#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include "component/cpu/x86/diagnostics/runtime_profile_config.h"
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>

#if !defined(PC_CI_RUNTIME_PROFILES)
#error This directed test requires PC_CI_RUNTIME_PROFILES
#endif

namespace {
constexpr u32 once = 0x1000, a = 0x1010, b = 0x1020;
constexpr u32 collision = a + 0x4000, halt_at = 0x6000;

X86::block_onehit_guest_snapshot snapshot(PC::core &pc) {
    return pc.cpu.visit([](auto &cpu) { return cpu.block_onehit_snapshot(); });
}

bool require(bool ok, const char *message) {
    if (!ok) std::fprintf(stderr, "one-hit guest cycles: %s\n", message);
    return ok;
}

void one_block(PC::core &pc, u64 &master, u64 requested = 1) {
    const i64 deadline = static_cast<i64>(master + requested);
    pc.cpu.visit([&](auto &cpu) { cpu.run(&master, &deadline, master + requested); });
}

bool closed(const X86::block_onehit_guest_snapshot &s) {
    return require(s.profile_enabled && s.native_coverage_complete &&
                   !s.open_block && s.accounting_valid && !s.clock_regressions,
                   "a pure-CI scheduler boundary must have a complete, valid census") &&
           require(s.elapsed_guest_cycles ==
                       s.block_cycles + s.idle_cycles + s.other_guest_cycles,
                   "modeled guest cycles partition into block, idle and other work");
}

int payload(void *ptr) {
    auto &pc = *static_cast<PC::core *>(ptr);
    u64 master = 0;
    const auto check_pc = [&](u32 expected, const char *message) {
        return require(pc.cpu.regs().EIP == expected, message);
    };
    one_block(pc, master); // one-time MOV AX,imm16; JMP a
    const auto s1 = snapshot(pc);
    if (!closed(s1) || !check_pc(a, "one-time owner must land at A") ||
        !require(s1.block_visits == 1 && s1.singleton_identities == 1 &&
                 s1.singleton_cycles == s1.block_cycles && s1.block_cycles > 0,
                 "the first executed owner supplies all block guest cycles")) return 10;

    one_block(pc, master); // A first visit
    const auto s2 = snapshot(pc);
    if (!closed(s2) || !check_pc(b, "A must land at B") ||
        !require(s2.block_visits == 2 && s2.singleton_identities == 2,
                 "A is a distinct first-use owner")) return 11;
    const u64 a_first = s2.block_cycles - s1.block_cycles;
    if (!require(a_first > 0, "A has charged modeled cycles")) return 12;

    one_block(pc, master); // B first visit, three NOPs + ADD + JMP
    const auto s3 = snapshot(pc);
    const u64 b_first = s3.block_cycles - s2.block_cycles;
    if (!closed(s3) || !check_pc(a, "B must loop to A") ||
        !require(s3.block_visits == 3 && s3.singleton_identities == 3 &&
                 b_first > a_first, "B's larger body charges more cycles than A")) return 13;

    one_block(pc, master); // A second visit
    const auto s4 = snapshot(pc);
    if (!closed(s4) || !check_pc(b, "second A must land at B") ||
        !require(s4.block_visits == 4 && s4.singleton_identities == 2 &&
                 s4.singleton_cycles == s3.singleton_cycles - a_first,
                 "second A visit removes its entire first-visit cycle contribution")) return 14;

    one_block(pc, master); // B second visit
    const auto s5 = snapshot(pc);
    if (!closed(s5) || !check_pc(a, "second B must loop to A") ||
        !require(s5.block_visits == 5 && s5.singleton_identities == 1 &&
                 s5.singleton_cycles == s1.block_cycles,
                 "only the one-time owner remains in the numerator")) return 15;

    one_block(pc, master); // A third visit
    const auto s6 = snapshot(pc);
    if (!closed(s6) || !require(s6.singleton_identities == 1 &&
                                s6.singleton_cycles == s1.block_cycles,
                                "later visits never re-add a multi-hit owner")) return 16;

    // This physical address differs only above the 16K front-cache index bits.
    // It displaces A's front-cache placement but not A's persistent logical key.
    pc.cpu.regs().EIP = collision;
    one_block(pc, master);
    const auto displaced = snapshot(pc);
    if (!closed(displaced) || !check_pc(collision, "collision owner loops locally") ||
        !require(displaced.singleton_identities == 2,
                 "colliding placement is a distinct code identity")) return 17;
    pc.cpu.regs().EIP = a;
    one_block(pc, master);
    const auto revisited = snapshot(pc);
    if (!closed(revisited) || !check_pc(b, "revisited A still executes") ||
        !require(revisited.block_visits == displaced.block_visits + 1 &&
                 revisited.singleton_identities == displaced.singleton_identities &&
                 revisited.singleton_cycles == displaced.singleton_cycles,
                 "front-cache displacement does not invent a new A identity")) return 18;

    pc.cpu.regs().EIP = halt_at;
    one_block(pc, master); // HLT instruction belongs to its one-time owner
    const auto before_idle = snapshot(pc);
    if (!closed(before_idle) || !require(pc.cpu.halted(), "HLT must enter idle state")) return 19;
    one_block(pc, master, 1000);
    const auto after_idle = snapshot(pc);
    if (!closed(after_idle) ||
        !require(after_idle.block_visits == before_idle.block_visits &&
                 after_idle.block_cycles == before_idle.block_cycles &&
                 after_idle.singleton_cycles == before_idle.singleton_cycles &&
                 after_idle.idle_cycles == before_idle.idle_cycles + 1000 &&
                 after_idle.elapsed_guest_cycles == before_idle.elapsed_guest_cycles + 1000,
                 "HLT waiting changes only idle and elapsed guest cycles")) return 20;
    std::printf("EL1 one-hit guest cycles: visits=%llu block=%llu single=%llu elapsed=%llu idle=%llu PASS\n",
        (unsigned long long) after_idle.block_visits,
        (unsigned long long) after_idle.block_cycles,
        (unsigned long long) after_idle.singleton_cycles,
        (unsigned long long) after_idle.elapsed_guest_cycles,
        (unsigned long long) after_idle.idle_cycles);
    return 0;
}

int run() {
    system_config config{};
    config.pc_cpu = static_cast<i32>(PC::cpu_kind::pentium3);
    config.pc_bios = 1;
    config.pc_ram_mb = 16;
    config.pc_cpu_mhz = 500;
    config.pc_execution.native = false;
    config.pc_execution.asynchronous = false;
    config.pc_execution.hot_threshold = 0;
    config.pc_execution.shared_cfg = false; // retain separate A/B CI owners
    config.pc_execution.profiles.block_hotness = true;
    auto pc = std::make_unique<PC::core>(config);
    pc->reset();
    if (!pc->host_mmu_enabled || !el1::install_pc_memory()) return 2;
    const u8 once_code[]{0xb8, 0x34, 0x12, 0xeb, 0x0b};
    const u8 a_code[]{0x40, 0xeb, 0x0d};
    const u8 b_code[]{0x90, 0x90, 0x90, 0x83, 0xc0, 0x07, 0xeb, 0xe8};
    const u8 collision_code[]{0x43, 0xeb, 0xfd};
    std::memcpy(pc->ram_at(once), once_code, sizeof once_code);
    std::memcpy(pc->ram_at(a), a_code, sizeof a_code);
    std::memcpy(pc->ram_at(b), b_code, sizeof b_code);
    std::memcpy(pc->ram_at(collision), collision_code, sizeof collision_code);
    *pc->ram_at(halt_at) = 0xf4;
    pc->cpu.visit([](auto &cpu) {
        cpu.regs = X86::REGS{};
        cpu.regs.F.unpack(2);
        cpu.regs.EIP = once;
        cpu.regs.ESP = 0x7000;
        for (auto &seg : cpu.segd) {
            seg.base = 0; seg.limit = 0xffff; seg.db = false;
            seg.wr = seg.valid = true;
            seg.flat = seg.flat_write = false;
            seg.pl = 0;
        }
        cpu.native_mask_refresh();
    });
    X86::host_mmu::flush();
    const int result = el1::enter(payload, pc.get());
    const bool clean = el1::shutdown();
    el1::remove_pc_memory();
    return !clean ? 3 : result;
}
}

int main() {
    if (!el1::prepare_pc_memory()) return 4;
    int result = 1;
    std::thread worker([&] { result = run(); });
    worker.join();
    return result;
}
