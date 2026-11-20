// Real EL1 compilation/publication: MIR-0 executes while its optimized job is pending,
// including code changes and learned MMIO policies before the result is installed.
#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include "helpers/work_pool.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

namespace {
constexpr u32 entry = 0x10000, output = 0x18000, flag = output + 4;
struct context { PC::core *pc; std::string scenario; unsigned threshold; };

void run_phase(PC::core &pc, u64 cycles = 50000) {
    // PC cached chains stop at device events, not the soft run_for_cycles budget.
    // An actual phase deadline ensures the next call executes rather than paying off overshoot.
    pc.scheduler.only_add_abs_w_tag(pc.clock.master_cycles + cycles, 0, nullptr,
        [](void *, u64, u64, u32) {}, nullptr, 9);
    pc.scheduler.run_til_tag<false, scheduler_execution::bus_cpu_split>(9);
}

int payload(void *arg) {
    auto &state = *static_cast<context *>(arg);
    auto &pc = *state.pc;
    const auto dump = [&](const char *where) { pc.cpu.visit([&](auto &cpu) {
        const auto c = cpu.native_compile_debug();
        const auto n = cpu.native_debug();
        u32 flag_value{}; std::memcpy(&flag_value, pc.ram_at(flag), 4);
        std::fprintf(stderr, "%s eip=%x eax=%u ebx=%u edi=%x flag=%u add=%u quick=%llu upgrades=%llu native=%llu\n",
                     where, cpu.regs.EIP, cpu.regs.EAX, cpu.regs.EBX, cpu.regs.EDI, flag_value,
                     *pc.ram_at(entry + 3), (unsigned long long)c.quick_compiles,
                     (unsigned long long)c.upgrade_compiles, (unsigned long long)n.entries_native);
    }); };
    // The first tier is the copied baseline.
    const auto quick = [&] { return pc.cpu.visit([](auto &cpu) {
        const auto c = cpu.native_compile_debug();
        return c.quick_compiles + c.baseline_compiles; }); };
    const auto upgrades = [&] { return pc.cpu.visit([](auto &cpu) {
        return cpu.native_compile_debug().upgrade_compiles; }); };
    const auto installed = [&] { return pc.cpu.visit([](auto &cpu) {
        return cpu.native_compile_debug().upgrades_adopted; }); };
    const auto pushes = [&] { return pc.cpu.visit([](auto &cpu) {
        return cpu.native_compile_debug().upgrade_ring_pushes; }); };
    const auto frame = [&] { pc.cpu.visit([](auto &cpu) { cpu.begin_ctrans_frame(); }); };
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW) && defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (!pc.cpu.visit([](auto &cpu) { return cpu.native_test_promotion_owner_index(); }))
        return 21;
#endif
    run_phase(pc, 1);
    if (quick()) return 10; // neither threshold may compile the first visit
    for (unsigned n = 0; n < 5000; ++n) {
        run_phase(pc);
        if (quick() && pc.cpu.visit([](auto &cpu) { return cpu.native_debug().entries_native; }))
            break;
    }
    dump("warm");
    if (!quick() || pc.cpu.regs().EBX != 3 * pc.cpu.regs().EAX) return 11;
    const auto first_body = pc.cpu.visit([](auto &cpu) {
        return static_cast<void **>(cpu.native_host_dispatch_aperture)[entry];
    });
    // A copied body counts its entries and pushes itself onto the upgrade ring once, on
    // exactly the threshold; nothing is queued for compilation before a frame boundary.
    for (unsigned n = 0; n < 5000 && !pushes(); ++n)
        run_phase(pc);
    const u64 pushed = pushes();
    for (unsigned n = 0; n < 20; ++n)
        run_phase(pc);
    if (!pushed || pushes() != pushed || upgrades()) return 22;
    frame(); // queue the optimized version; keep executing the first tier until it finishes
    const u32 start = pc.cpu.regs().EAX;
    for (unsigned n = 0; n < 5000 && !upgrades(); ++n)
        run_phase(pc);
    if (!upgrades() || installed() || pc.cpu.regs().EAX == start) return 12;
    if (pc.cpu.regs().EBX != 3 * pc.cpu.regs().EAX) return 13;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW) && defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (state.scenario == "normal") {
        u32 binding = 0;
        for (unsigned n = 0; n < 5000 && !binding; ++n) {
            binding = pc.cpu.visit([](auto &cpu) {
                return cpu.native_test_deferred_upgrade_bind();
            });
            if (!binding) run_phase(pc);
        }
        if (binding != 1) return 21;
    }
#endif
    const u32 before_a = pc.cpu.regs().EAX, before_b = pc.cpu.regs().EBX;
    if (state.scenario == "smc") {
        const u32 change = 1;
        std::memcpy(pc.ram_at(flag), &change, sizeof(change));
        run_phase(pc); // guest changes ADD imm8 from 3 to 5
        dump("smc");
        if (*pc.ram_at(entry + 3) != 5) return 14;
    } else if (state.scenario == "mmio") {
        pc.cpu.regs().EDI = 0xb8000; // same live native store now reaches VGA memory
        run_phase(pc);
        dump("mmio");
    }
    frame(); // old completion must not resurrect an obsolete memory policy or code mapping
    for (unsigned n = 0; n < 200; ++n) {
        run_phase(pc);
        frame();
    }
    const u32 a = pc.cpu.regs().EAX, b = pc.cpu.regs().EBX;
    if (state.scenario == "smc") {
        if (b - before_b != 5 * (a - before_a) - 2) return 15;
    } else if (b != 3 * a) return 16;
    u32 stored{}; std::memcpy(&stored, pc.ram_at(output), sizeof(stored));
    if (stored != b || !installed()) return 17;
    return pc.cpu.visit([&](auto &cpu) {
        const auto c = cpu.native_compile_debug();
        const auto errors = cpu.native_entry_layout_errors();
        if (!cpu.native_host_dispatch_prefix_owner_is_direct(entry, true) ||
            static_cast<void **>(cpu.native_host_dispatch_aperture)[entry] == first_body) return 20;
        std::printf("threshold=%u scenario=%s quick=%llu optimized=%llu adopted=%llu discarded=%llu "
                    "ring-pushes=%llu prefix-errors=%llu eax=%u ebx=%u\n", state.threshold,
                    state.scenario.c_str(),
                    (unsigned long long)c.quick_compiles, (unsigned long long)c.upgrade_compiles,
                    (unsigned long long)c.upgrades_adopted, (unsigned long long)c.upgrades_discarded,
                    (unsigned long long)c.upgrade_ring_pushes, (unsigned long long)errors, a, b);
        if (errors) return 18;
        if (state.scenario == "mmio" && !c.upgrades_discarded) return 19;
        return 0;
    });
}

int run(unsigned threshold, const std::string &scenario) {
    system_config config{};
    config.pc_cpu = i32(PC::cpu_kind::pentium3);
    config.pc_ram_mb = 16; config.pc_bios = 1; config.pc_cpu_mhz = 500;
    config.pc_execution = {.native = true, .asynchronous = true, .hot_threshold = threshold,
                          .tiered_compilation = true, .shared_cfg = true};
    auto *pc = new PC::core(config);
    pc->reset();
    pc->scheduler.run.func[1] = pc->scheduler.run.func[0];
    if (!pc->host_mmu_enabled || !el1::install_pc_memory()) return 2;
    const u8 code[] = {
        0x40, 0x83, 0xc3, 3, 0x88, 0x07, 0x89, 0x1d, 0, 0x80, 1, 0,
        0x83, 0x3d, 4, 0x80, 1, 0, 0, 0x75, 2, 0xeb, 0xe9,
        0xc6, 0x05, 3, 0, 1, 0, 5,
        0xc7, 0x05, 4, 0x80, 1, 0, 0, 0, 0, 0, 0xeb, 0xd6};
    std::memcpy(pc->ram_at(entry), code, sizeof(code));
    const u32 pde = 0x2007;
    std::memcpy(pc->ram_at(0x1000), &pde, sizeof(pde));
    for (u32 page = 0; page < 1024; ++page) {
        const u32 pte = (page << 12) | 0x67;
        std::memcpy(pc->ram_at(0x2000 + page * 4), &pte, sizeof(pte));
    }
    pc->cpu.visit([&](auto &cpu) {
        cpu.regs = X86::REGS{};
        cpu.regs.CR0 = 0x80000001; cpu.regs.CR3 = 0x1000;
        cpu.regs.CS = 0x1b;
        cpu.regs.SS = cpu.regs.DS = cpu.regs.ES = cpu.regs.FS = cpu.regs.GS = 0x23;
        cpu.regs.EIP = entry; cpu.regs.ESP = 0x31000; cpu.regs.EDI = 0x1a000;
        cpu.regs.F.unpack(2);
        for (auto &d : cpu.segd) {
            d.base = 0; d.limit = 0xffffffff;
            d.db = d.wr = d.valid = d.flat = d.flat_write = true; d.pl = 3;
        }
        cpu.native_mask_refresh();
    });
    X86::host_mmu::flush();
    context state{pc, scenario, threshold};
    int result = el1::enter(payload, &state);
    if (!el1::shutdown()) result = 3;
    el1::remove_pc_memory();
    delete pc; // drain before any artifact/queue/context is destroyed
    std::printf("EL1 tiered result=%d %s\n", result, result ? "FAIL" : "PASS");
    return result;
}
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    if (std::string(argv[1]) != "8" && std::string(argv[1]) != "64") return 2;
    const unsigned threshold = std::string(argv[1]) == "8" ? 8 : 64;
    const std::string scenario(argv[2]);
    if (scenario != "normal" && scenario != "smc" && scenario != "mmio") return 2;
    g_work_pool.configure(1);
    if (!el1::prepare_pc_memory()) return 4;
    int result = 1;
    std::thread worker([&] { result = run(threshold, scenario); });
    worker.join();
    return result;
}
