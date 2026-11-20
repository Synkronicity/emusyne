// Protected source writes through the real PC scheduler, CPU and EL1 backend.
// Expected architectural results are explicit; neither execution tier is an oracle.
#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include <cstdio>
#include <cstring>
#include <string_view>
#include <thread>
#include <vector>

namespace {
constexpr u32 done = 0x20000, alias = 0x30000, inactive = 0x60000;
constexpr u32 data = 0x40000, stack = 0x51000;
constexpr u32 old_value = 0x112233ff, new_value = 0x55667788;

struct fixture {
    PC::core *pc{};
    std::string_view operation;
    bool native{}, cfg{}, alias_store{};
    u32 entry{}, immediate{}, target{}, expected{};
    bool inactive_released{}, inactive_revalidated{};
    // inactive-string: the string-release counts across the first run, and across a second run
    // after the page's code ran and re-protected it.
    u64 runs_first{}, early_first{}, runs_again{}, early_again{};
    bool again_exact{};
    u64 faults_before{}, faults_after{}, native_before{}, native_after{};
    u64 code_bails_before{}, code_bails_after{};
};

void run_phase(PC::core &pc) {
    pc.scheduler.only_add_abs_w_tag(pc.clock.master_cycles + 2'000, 0, nullptr,
        [](void *, u64, u64, u32) {}, nullptr, 9);
    pc.scheduler.run_til_tag<false, scheduler_execution::bus_cpu_split>(9);
}

int payload(void *opaque) {
    auto &s = *static_cast<fixture *>(opaque);
    auto &pc = *s.pc;
    const u32 entry = s.entry;
    // First execute these exact instruction bytes with a data-only destination.
    // This prevents a first-use CI invocation from masquerading as native SMC.
    const auto initial = pc.cpu.regs();
    for (u32 trial = 0; trial != 16; ++trial) {
        pc.cpu.regs() = initial;
        pc.cpu.visit([](auto &cpu) { cpu.native_mask_refresh(); });
        run_phase(pc);
        if (pc.cpu.regs().EIP != done || pc.cpu.regs().EBX != old_value) return 10;
        s.native_before = pc.cpu.visit([](auto &cpu) {
            return cpu.native_debug().entries_native;
        });
        if (!s.native || (trial != 0 && s.native_before && pc.cpu.visit([&](auto &cpu) {
                return cpu.native_host_dispatch_prefix_owner_is_direct(entry, true);
            }))) break;
    }
    if (s.native && (!s.native_before || !pc.cpu.visit([&](auto &cpu) {
            return cpu.native_host_dispatch_prefix_owner_is_direct(entry, true);
        }))) return 11;

    const bool on_inactive = s.operation == "inactive" || s.operation == "inactive-string";
    if (on_inactive) {
        pc.cpu.regs() = initial;
        pc.cpu.regs().EIP = inactive;
        pc.cpu.visit([](auto &cpu) { cpu.native_mask_refresh(); });
        run_phase(pc);
        if (pc.cpu.regs().EBP != old_value || !pc.cpu.visit([](auto &cpu) {
                return cpu.host_mmu_physical_is_code(inactive);
            })) return 12;
    }
    pc.cpu.regs() = initial;
    pc.cpu.regs().EDI = s.alias_store ? alias + s.immediate - entry : s.target;
    if (s.operation == "offspan" || s.operation == "movs-offspan")
        pc.cpu.regs().EDI = entry + 0x800;
    if (s.operation == "rep-backwards") pc.cpu.regs().EDI += 3;
    if (s.operation == "inactive-string") pc.cpu.regs().EDI = inactive + 0x100;
    pc.cpu.visit([](auto &cpu) { cpu.native_mask_refresh(); });
    s.code_bails_before = pc.cpu.visit([](auto &cpu) {
        return cpu.native_checked_write_bails;
    });
    using X86::host_mmu::fault_outcome;
    const auto outcomes = [](fault_outcome outcome) { return X86::host_mmu::fault_outcome_count(outcome); };
    const u64 runs_before = outcomes(fault_outcome::code_string_release);
    const u64 early_before = outcomes(fault_outcome::code_string_early);
    s.faults_before = el1::get_resident_memory_stats().faults;
    run_phase(pc);
    s.runs_first = outcomes(fault_outcome::code_string_release) - runs_before;
    s.early_first = outcomes(fault_outcome::code_string_early) - early_before;
    s.faults_after = el1::get_resident_memory_stats().faults;
    s.native_after = pc.cpu.visit([](auto &cpu) {
        return cpu.native_debug().entries_native;
    });
    s.code_bails_after = pc.cpu.visit([](auto &cpu) {
        return cpu.native_checked_write_bails;
    });
    if (on_inactive) {
        s.inactive_released = !pc.cpu.visit([](auto &cpu) {
            return cpu.host_mmu_physical_is_code(inactive);
        });
        const auto result = pc.cpu.regs();
        pc.cpu.regs().EIP = inactive;
        pc.cpu.visit([](auto &cpu) { cpu.native_mask_refresh(); });
        run_phase(pc);
        // The string stores leave the page's code as it was; the store form rewrites it.
        const u32 runs = s.operation == "inactive" ? new_value : old_value;
        s.inactive_revalidated = pc.cpu.regs().EBP == runs && pc.cpu.visit([](auto &cpu) {
            return cpu.host_mmu_physical_is_code(inactive);
        });
        if (s.operation == "inactive-string") {
            // Its code ran and re-protected the page: the same string stores release it at the
            // first, not after another run.
            pc.cpu.regs() = initial;
            pc.cpu.regs().EDI = inactive + 0x100;
            pc.cpu.visit([](auto &cpu) { cpu.native_mask_refresh(); });
            const u64 runs_again = outcomes(fault_outcome::code_string_release);
            const u64 early_again = outcomes(fault_outcome::code_string_early);
            run_phase(pc);
            s.runs_again = outcomes(fault_outcome::code_string_release) - runs_again;
            s.early_again = outcomes(fault_outcome::code_string_early) - early_again;
            bool zero = true;
            for (u32 n = 0; n < 0x100; ++n) zero &= pc.ram_at(inactive + 0x100 + n)[0] == 0;
            s.again_exact = zero && pc.cpu.regs().EIP == done && pc.cpu.regs().ECX == 0 &&
                pc.cpu.regs().EDI == inactive + 0x200;
        }
        pc.cpu.regs() = result;
    }
    return 0;
}

int run(std::string_view tier, std::string_view operation, bool cfg) {
    const bool copied = tier == "copied";
    const bool native = tier == "native" || copied, aliased = operation == "alias";
    const bool rmw = operation == "rmw", exchange = operation == "xchg";
    const bool rep = operation == "rep" || operation == "rep-backwards";
    const bool backwards = operation == "rep-backwards";
    // A string store without REP beside code: its cell stays raw, like every string form.
    const bool movs = operation == "movs-offspan";
    const bool offspan = operation == "offspan" || movs;
    // REP STOSB of 256 unchanged zero bytes onto the inactive code page: string stores stay raw and
    // fault for each element until a run of them releases the page (repeated_string_code_store).
    const bool string = operation == "inactive-string";
    // FSTP m80, which the copied tier leaves to its exact service and MIR to a whole-cell helper, over
    // the running owner: the immediate takes the operand's first bytes, the NOPs behind it the rest.
    const bool fstp80 = operation == "fstp80";
    const u32 entry = operation == "cross-page" ? 0x10ff8 : 0x10000;
    system_config config{};
    config.pc_cpu = i32(PC::cpu_kind::pentium3);
    config.pc_ram_mb = 16; config.pc_bios = 1; config.pc_cpu_mhz = 500;
    config.pc_execution = {.native = native, .asynchronous = false,
                           .hot_threshold = 0, .shared_cfg = cfg};
    if (copied) {
        config.pc_execution.asynchronous = true;
        config.pc_execution.hot_threshold = UINT32_MAX;
        config.pc_execution.tiered_compilation = true;
        config.pc_execution.mir_upgrades = false;
        config.pc_execution.baseline_threshold = 1;
    }
    auto *machine = new PC::core(config);
    auto &pc = *machine;
    pc.reset();
    pc.scheduler.run.func[1] = pc.scheduler.run.func[0];
    if (!pc.host_mmu_enabled || !el1::install_pc_memory()) return 2;

    const auto put32 = [&](u32 address, u32 value) {
        std::memcpy(pc.ram_at(address), &value, sizeof(value));
    };
    put32(0x1000, 0x2007);
    for (u32 page = 0; page < 1024; ++page)
        put32(0x2000 + page * 4, (page << 12) | 0x67);
    put32(0x2000 + (alias >> 12) * 4, (entry & ~0xfffu) | 0x67);
    put32(data, new_value);
    put32(data + 0x100, 0x12345678);
    if (fstp80) {
        // Exact as a float (narrow x87 keeps only those bits): immediate 0, then ADD DH,DH; NOP;
        // NOP; TEST AL,3F.
        const u8 m80[10]{0, 0, 0, 0, 0x00, 0xf6, 0x90, 0x90, 0xa8, 0x3f};
        std::memcpy(pc.ram_at(data + 0x200), m80, sizeof m80);
    }
    pc.ram_at(done)[0] = 0xeb; pc.ram_at(done)[1] = 0xfe;
    pc.ram_at(inactive)[0] = 0xbd; // MOV EBP, immediate; JMP done
    put32(inactive + 1, old_value);
    pc.ram_at(inactive)[5] = 0xe9;
    put32(inactive + 6, done - (inactive + 10));

    std::vector<u8> program;
    const auto imm32 = [&](u32 value) {
        for (u32 byte = 0; byte != 4; ++byte) program.push_back(u8(value >> (8 * byte)));
    };
    if (rep) {
        program.insert(program.end(), {0xf3, 0xa4}); // REP MOVSB
    } else if (string) {
        program.insert(program.end(), {0xf3, 0xaa}); // REP STOSB
    } else if (movs) {
        program.push_back(0xa5); // MOVSD
    } else {
        program.push_back(0x46); // INC ESI must retire only once.
        if (rmw) program.insert(program.end(), {0x80, 0x07, 0x01}); // ADD byte [EDI],1
        else if (exchange) program.insert(program.end(), {0x87, 0x07}); // XCHG [EDI],EAX
        else if (fstp80) {
            program.insert(program.end(), {0xdb, 0xe3, 0xdb, 0x2d}); // FNINIT; FLD tbyte [data+0x200]
            imm32(data + 0x200);
            program.insert(program.end(), {0xdb, 0x3f}); // FSTP tbyte [EDI]
        }
        else program.insert(program.end(), {0x89, 0x07}); // MOV [EDI],EAX
        program.insert(program.end(), {0x9c, 0x5a}); // PUSHFD; POP EDX
    }
    program.push_back(0xbb); // This immediate belongs to the executing owner.
    const u32 immediate = entry + u32(program.size());
    imm32(old_value);
    if (fstp80) program.insert(program.end(), 6, u8(0x90));
    program.push_back(0xe9);
    imm32(done - (entry + u32(program.size()) + 4));
    std::memcpy(pc.ram_at(entry), program.data(), program.size());

    pc.cpu.visit([&](auto &cpu) {
        cpu.regs = X86::REGS{};
        cpu.regs.CR0 = 0x80000001; cpu.regs.CR3 = 0x1000;
        cpu.regs.CS = 0x1b;
        cpu.regs.SS = cpu.regs.DS = cpu.regs.ES = cpu.regs.FS = cpu.regs.GS = 0x23;
        cpu.regs.EIP = entry; cpu.regs.ESP = stack;
        cpu.regs.EAX = operation == "unchanged" ? old_value : string ? 0 : new_value;
        cpu.regs.EDI = data + 0x100 + (backwards ? 3 : 0);
        cpu.regs.ESI = rep ? data + (backwards ? 3 : 0) : movs ? data : 0;
        cpu.regs.ECX = rep ? 4 : string ? 0x100 : 0;
        cpu.regs.F.unpack(backwards ? 0x402 : 2);
        for (auto &segment : cpu.segd) {
            segment.base = 0; segment.limit = 0xffffffff;
            segment.db = segment.wr = segment.valid = true;
            segment.flat = segment.flat_write = true; segment.pl = 3;
        }
        cpu.native_mask_refresh();
    });
    X86::host_mmu::flush();
    fixture s{&pc, operation, native, cfg, aliased, entry, immediate,
              operation == "inactive" ? inactive + 1 : immediate,
              operation == "unchanged" || offspan || string ||
              operation == "inactive" ? old_value :
              rmw ? old_value & 0xffffff00u : fstp80 ? 0u : new_value};
    int result = el1::enter(payload, &s);
    u32 observed{};
    std::memcpy(&observed, pc.ram_at(immediate), 4);
    const auto &regs = pc.cpu.regs();
    const bool native_source_handoff = native && operation != "unchanged" &&
        !offspan && operation != "inactive" && !string;
    // First-entry compilation installs each rewritten owner version on its entry and runs it
    // natively, so every REP element that changes the running source hands off once.
    const u64 expected_handoffs = native_source_handoff ? (rep ? 4u : 1u) : 0u;
    // Only the copied tier stores these raw first: the others have no fault or hand-off to count.
    bool ok = result == 0 && observed == s.expected && regs.EBX == s.expected &&
              regs.EIP == done && regs.ESP == stack &&
              (fstp80 || (s.faults_after > s.faults_before &&
                          s.code_bails_after - s.code_bails_before == expected_handoffs));
    if (rep) {
        ok &= regs.ECX == 0 && regs.ESI == (backwards ? data - 1 : data + 4) &&
              regs.EDI == (backwards ? immediate - 1 : immediate + 4);
    } else if (string) {
        ok &= regs.ECX == 0 && regs.EDI == inactive + 0x200 && regs.EAX == 0 &&
              s.inactive_released && s.inactive_revalidated && s.runs_first == 1 &&
              s.early_first == 0 && s.again_exact && s.runs_again == 0 && s.early_again == 1;
        for (u32 n = 0; n < 0x100; ++n) ok &= pc.ram_at(inactive + 0x100 + n)[0] == 0;
    } else if (movs) {
        ok &= regs.ESI == data + 4 && regs.EDI == entry + 0x804 && regs.EAX == new_value;
    } else {
        ok &= regs.ESI == 1 && regs.EAX == (exchange ? old_value :
                  operation == "unchanged" ? old_value : new_value);
        if (rmw) ok &= (regs.EDX & 0x8d5) == 0x55; // FF+1: CF/PF/AF/ZF, no SF/OF.
    }
    if (offspan) {
        u32 stored{}; std::memcpy(&stored, pc.ram_at(entry + 0x800), 4);
        ok &= stored == new_value;
    }
    if (operation == "inactive") {
        u32 stored{}; std::memcpy(&stored, pc.ram_at(inactive + 1), 4);
        ok &= stored == new_value && s.inactive_released && s.inactive_revalidated;
    }
    ok &= pc.cpu.visit([&](auto &cpu) {
        const auto counts = cpu.native_debug();
        return cpu.host_mmu_physical_is_code(entry) &&
            (native ? s.native_after > s.native_before : counts.compiles == 0 &&
                                                       counts.entries_native == 0);
    });
    std::printf("SMC tier=%.*s op=%.*s cfg=%u result=%d eip=%08x eax=%08x ebx=%08x "
                "edx=%08x esi=%08x edi=%08x memory=%08x expected=%08x "
                "faults=%llu native=%llu code-bails=%llu string-runs=%llu/%llu "
                "string-early=%llu/%llu %s\n",
                int(tier.size()), tier.data(), int(operation.size()), operation.data(), cfg,
                result, regs.EIP, regs.EAX, regs.EBX, regs.EDX, regs.ESI, regs.EDI,
                observed, s.expected, (unsigned long long)(s.faults_after - s.faults_before),
                (unsigned long long)(s.native_after - s.native_before),
                (unsigned long long)(s.code_bails_after - s.code_bails_before),
                (unsigned long long)s.runs_first, (unsigned long long)s.runs_again,
                (unsigned long long)s.early_first, (unsigned long long)s.early_again,
                ok ? "PASS" : "FAIL");
    if (!el1::shutdown()) ok = false;
    el1::remove_pc_memory();
    delete machine;
    return ok ? 0 : 1;
}
}

int main(int argc, char **argv) {
    if (argc != 4) return 2;
    const std::string_view tier = argv[1], operation = argv[2], graph = argv[3];
    if ((tier != "ci" && tier != "native" && tier != "copied") ||
        (graph != "linear" && graph != "cfg")) return 2;
    if (operation != "store" && operation != "unchanged" && operation != "offspan" &&
        operation != "alias" && operation != "rmw" && operation != "xchg" &&
        operation != "rep" && operation != "rep-backwards" && operation != "movs-offspan" &&
        operation != "cross-page" && operation != "inactive" &&
        operation != "inactive-string" && operation != "fstp80") return 2;
    if (!el1::prepare_pc_memory()) return 3;
    int result = 1;
    std::thread worker([&] { result = run(tier, operation, graph == "cfg"); });
    worker.join();
    return result;
}
