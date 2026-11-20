// Separate processes exercise cold save, warm compile-ahead and live-byte mismatch
// through the production EL1 backend. No ROMs, disks or legacy backend required.
#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

namespace {
constexpr u32 entry = 0x10000, writer = 0x12000, output = 0x18000, iterations = 10000;
struct context {
    PC::core *pc;
    u64 native_entries{}, adopted{}, layout_errors{};
    bool direct{}, code_write{};
};
int payload(void *arg) {
    auto &state = *static_cast<context *>(arg);
    auto &pc = *state.pc;
    pc.scheduler.run_for_cycles(200000);
    if (state.code_write) {
        // Reenter the warm-loaded entry after a separate guest block writes its code page.
        pc.cpu.visit([](auto &cpu) { cpu.regs.EIP = writer; });
        pc.scheduler.only_add_abs_w_tag(pc.clock.master_cycles + 200000, 0, nullptr,
            [](void *, u64, u64, u32) {}, nullptr, 9);
        pc.scheduler.run_til_tag<false, scheduler_execution::bus_cpu_split>(9);
    }
    // The dispatch aperture is mapped only inside EL1; inspect it before returning.
    pc.cpu.visit([&](auto &cpu) {
        const auto native = cpu.native_debug();
        state.native_entries = native.entries_native;
        state.adopted = native.adopted;
        state.direct = cpu.native_host_dispatch_prefix_owner_is_direct(entry, true);
        state.layout_errors = cpu.native_entry_layout_errors();
    });
    return 0;
}

int run(const char *path, bool changed, bool warm, bool enabled, bool code_write) {
    system_config config{};
    config.pc_cpu = i32(PC::cpu_kind::pentium3);
    config.pc_ram_mb = 16; config.pc_bios = 1; config.pc_cpu_mhz = 400;
    config.pc_execution = {.native = true, .asynchronous = true, .hot_threshold = 0,
                          .shared_cfg = false, .catalog = {.path = enabled ? path : "", .limit = 16}};
    auto *pc = new PC::core(config);
    pc->reset();
    pc->scheduler.run.func[1] = pc->scheduler.run.func[0];
    if (!pc->host_mmu_enabled || !el1::install_pc_memory()) return 2;
    // INC EAX / ADD EBX,imm8 / DEC ECX / JNZ entry / MOV [output],EAX / JMP self.
    u8 code[] = {0x40, 0x83, 0xc3, 3, 0x49, 0x75, 0xf9,
                 0xa3, 0, 0x80, 1, 0, 0xeb, 0xfe};
    if (changed) code[3] = 5;
    std::memcpy(pc->ram_at(entry), code, sizeof(code));
    if (code_write) {
        // Same-byte SMC retains the catalogue's byte identity while requiring the generated
        // validator to consult the code-page state and version tables on the next entry.
        u8 writer_code[] = {0xc6, 0x05, 3, 0, 1, 0, 3,
                            0xb9, 1, 0, 0, 0,
                            0xe9, 0, 0, 0, 0};
        const i32 back = static_cast<i32>(entry) - static_cast<i32>(writer + sizeof(writer_code));
        std::memcpy(writer_code + 13, &back, sizeof(back));
        std::memcpy(pc->ram_at(writer), writer_code, sizeof(writer_code));
    }
    // Identity-map the fixture as writable user RAM, as in the production HOT view.
    const u32 pde = 0x2007;
    std::memcpy(pc->ram_at(0x1000), &pde, sizeof(pde));
    for (u32 page = 0; page < 1024; ++page) {
        const u32 pte = (page << 12) | 0x67;
        std::memcpy(pc->ram_at(0x2000 + page * 4), &pte, sizeof(pte));
    }
    pc->cpu.visit([&](auto &cpu) {
        cpu.regs = X86::REGS{};
        cpu.regs.CR0 = 0x80000001;
        cpu.regs.CR3 = 0x1000;
        cpu.regs.CS = 0x1b;
        cpu.regs.SS = cpu.regs.DS = cpu.regs.ES = cpu.regs.FS = cpu.regs.GS = 0x23;
        cpu.regs.EIP = entry; cpu.regs.ESP = 0x31000; cpu.regs.ECX = iterations;
        cpu.regs.F.unpack(2);
        for (auto &d : cpu.segd) {
            d.base = 0; d.limit = 0xffffffff;
            d.db = d.wr = d.valid = d.flat = d.flat_write = true; d.pl = 3;
        }
        cpu.native_mask_refresh();
    });
    // Give compile-ahead a bounded host-side window before any guest bytes execute.
    std::string policy;
    const auto compile_ready = [code_write](const std::string &text) {
        if (!code_write) return text.find(", compiled=3,") != std::string::npos;
        const auto at = text.find("loaded=");
        unsigned long long loaded{}, compiled{};
        return at != std::string::npos &&
               std::sscanf(text.c_str() + at, "loaded=%llu, compiled=%llu", &loaded, &compiled) == 2 &&
               loaded >= 3 && compiled >= loaded;
    };
    for (unsigned n = 0; n < 500; ++n) {
        policy = pc->cpu.visit([](auto &cpu) { return cpu.native_policy_debug().text; });
        if (!warm || compile_ready(policy)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    int result = 0;
    if (warm && !compile_ready(policy)) result = 3;
    X86::host_mmu::flush();
    context state{pc};
    state.code_write = code_write;
    if (!result) result = el1::enter(payload, &state);
    u32 value{}; std::memcpy(&value, pc->ram_at(output), sizeof(value));
    const u32 expected = iterations + (code_write ? 1 : 0);
    if (value != expected || pc->cpu.regs().EBX != expected * (changed ? 5 : 3)) {
        std::fprintf(stderr, "[el1-catalog] output=%u expected=%u eax=%u ebx=%u eip=%x\n",
                     value, expected, pc->cpu.regs().EAX, pc->cpu.regs().EBX,
                     pc->cpu.regs().EIP);
        result = 4;
    }
    policy = pc->cpu.visit([](auto &cpu) { return cpu.native_policy_debug().text; });
    if (warm && !changed && policy.find(", ready=0") != std::string::npos) result = 5;
    if (warm && (!state.native_entries || state.layout_errors || (!changed && !state.direct))) result = 8;
    std::printf("Native execution: entries=%llu adopted=%llu direct=%u prefix-errors=%llu\n",
                (unsigned long long)state.native_entries, (unsigned long long)state.adopted,
                state.direct, (unsigned long long)state.layout_errors);
    std::printf("%s\n", policy.c_str());
    if (!el1::shutdown()) result = 6;
    el1::remove_pc_memory();
    delete pc; // persistence after workers drain, outside EL1
    std::printf("EL1 catalogue changed=%u warm=%u result=%d %s\n",
                changed, warm, result, result ? "FAIL" : "PASS");
    return result;
}
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    const std::string mode = argv[2];
    if (mode != "cold" && mode != "warm" && mode != "changed" && mode != "off" &&
        mode != "write-cold" && mode != "write-warm") return 2;
    if (!el1::prepare_pc_memory()) return 7;
    int result = 1;
    std::thread worker([&] {
        result = run(argv[1], mode == "changed",
                     mode == "warm" || mode == "changed" || mode == "write-warm",
                     mode != "off", mode == "write-cold" || mode == "write-warm");
    });
    worker.join();
    return result;
}
