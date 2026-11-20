// x87 FOP/FIP/FDP publication at EL1: FADD m32 [eAX] (D8 00) has FOP 0, which is a real opcode,
// not "no note". A preceding block publishes FLD1's note (FOP 1E8h); FNSTENV after the FADD must
// see the FADD's FOP, FIP and FDP, in every tier.
#include <cstdlib>
#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

namespace {
struct context {
    PC::core *pc{};
    unsigned failures{};
};

void event(void *, u64, u64, u32) {}

int payload(void *ptr) {
    auto &c = *static_cast<context *>(ptr);
    auto &pc = *c.pc;
    const u64 due = pc.clock.master_cycles + 2'000'000;
    pc.scheduler.only_add_abs_w_tag(static_cast<i64>(due), due, &c, event, nullptr, 9);
    pc.scheduler.run_til_tag<false, scheduler_execution::bus_cpu_split>(9);
    u16 env[7];
    std::memcpy(env, pc.ram_at(0x3000), sizeof env);
    // 16-bit real-mode FNSTENV: FIP[15:0], FIP[19:16]:FOP, FDP[15:0], FDP[19:16].
    const u32 fop = env[4] & 0x7FF;
    const u32 fip = env[3] | (u32(env[4] >> 12) << 16);
    const u32 fdp = env[5] | (u32(env[6] >> 12) << 16);
    std::printf("fop=%03x fip=%05x fdp=%05x halted=%u\n", fop, fip, fdp, pc.cpu.halted());
    if (!pc.cpu.halted()) { std::fprintf(stderr, "x87 note test: code did not reach HLT\n"); c.failures++; }
    if (fop != 0) { std::fprintf(stderr, "x87 note test: FOP %03x, want 000 (FADD m32 [eAX])\n", fop); c.failures++; }
    if (fip != 0x100C) { std::fprintf(stderr, "x87 note test: FIP %05x, want 0100C\n", fip); c.failures++; }
    if (fdp != 0x2000) { std::fprintf(stderr, "x87 note test: FDP %05x, want 02000\n", fdp); c.failures++; }
    return c.failures ? 1 : 0;
}

int run(bool native) {
    system_config config{};
    config.pc_cpu = i32(PC::cpu_kind::pentium3);
    config.pc_bios = 1; config.pc_ram_mb = 16; config.pc_cpu_mhz = 500;
    config.pc_execution.native = native;
    config.pc_execution.asynchronous = false;
    config.pc_execution.hot_threshold = 0;
    config.pc_execution.shared_cfg = true;
    auto *pc = new PC::core(config);
    pc->reset();
    pc->scheduler.clear();
    pc->clock.reset();
    const u8 code[] = {
        0xDB, 0xE3,                         // 1000: fninit
        0xD9, 0xE8,                         // 1002: fld1 (its note: FOP 1E8h)
        0xEB, 0x00,                         // 1004: jmp 1006 (a block end publishes the note)
        0x66, 0xB8, 0x00, 0x20, 0x00, 0x00, // 1006: mov eax,2000h
        0x67, 0xD8, 0x00,                   // 100C: fadd dword [eax] (FOP 000h)
        0xD9, 0x36, 0x00, 0x30,             // 100F: fnstenv [3000h]
        0xF4};                              // 1013: hlt
    std::memcpy(pc->ram_at(0x1000), code, sizeof code);
    const float one = 1.0f;
    std::memcpy(pc->ram_at(0x2000), &one, sizeof one);
    pc->cpu.visit([](auto &cpu) {
        cpu.regs = X86::REGS{};
        cpu.regs.F.unpack(2);
        cpu.regs.EIP = 0x1000; cpu.regs.ESP = 0x8000;
        cpu.regs.IDTR.base = 0; cpu.regs.IDTR.limit = 0x3ff;
        for (auto &seg : cpu.segd) {
            seg.base = 0; seg.limit = 0xffff; seg.db = false;
            seg.wr = seg.valid = true; seg.flat = seg.flat_write = false; seg.pl = 0;
        }
        cpu.halted = false; cpu.pin_INTR = cpu.pin_NMI = cpu.interrupt_inhibit = false;
        cpu.native_mask_refresh();
    });
    context c{pc};
    if (!pc->host_mmu_enabled || !el1::install_pc_memory()) return 2;
    int result = el1::enter(payload, &c);
    if (!el1::shutdown()) result = 3;
    el1::remove_pc_memory();
    delete pc;
    std::printf("EL1 x87 note native=%u %s\n", native, result ? "FAIL" : "PASS");
    return result;
}
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (!el1::prepare_pc_memory()) return 3;
    int result = 1;
    std::thread worker([&] { result = run(std::string(argv[1]) == "native"); });
    worker.join();
    return result;
}
