// Real EL1 CFGs at CPL 0, the Xbox's code: memory instructions join a region where the board
// allows it (X86::core::region_supervisor_memory), and a wait loop the board leaves as idle time
// stays out of every region (X86::core::wait_loops_idle), a linear owner whose tail idles. Under a
// limited CS (the Xbox's games run under one) a region's internal edges are direct, and an edge
// leaving it past the limit raises #GP at its branch.
#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace X86 {
template<variants V> struct x86_region_test_access {
    // The instruction PCs of the live native region owner entered at entry; none without one.
    static std::vector<u32> region_pcs(core<V> &cpu, u32 entry) {
        for (const auto &[key, owner] : cpu.persistent_current) {
            if (owner->start_linear != entry || !owner->region_data() || !owner->native_live ||
                !owner->native)
                continue;
            std::vector<u32> pcs;
            for (const auto &node : owner->region_data()->graph.nodes) pcs.push_back(node.insn.pc);
            return pcs;
        }
        return {};
    }
};
template<variants V> std::vector<u32> cpl0_region_pcs(core<V> &cpu, u32 entry) {
    return x86_region_test_access<V>::region_pcs(cpu, entry);
}
}

namespace {
constexpr u32 pd = 0x1000, pt = 0x2000, gdt = 0x4000, idt = 0x5000, code = 0x10000, input = 0x40000;
constexpr u32 output = 0x50000, done = 0x52000, stack = 0x61000, cs_limit = 0x1ffff;
// A branch at the end of the limited CS: its taken target lies past the limit.
constexpr u32 limit_entry = 0x1ff00, beyond = 0x20010;
void put32(PC::core &pc, u32 address, u32 value) { std::memcpy(pc.ram_at(address), &value, 4); }
u32 get32(PC::core &pc, u32 address) { u32 value; std::memcpy(&value, pc.ram_at(address), 4); return value; }
struct program {
    std::vector<u8> bytes;
    void emit(std::initializer_list<u8> b) { bytes.insert(bytes.end(), b); }
    void imm(u32 v) { for (u32 n = 0; n < 4; ++n) bytes.push_back(static_cast<u8>(v >> (8 * n))); }
    u32 branch(u8 cond) {
        if (cond == 0xff) emit({0xe9}); else emit({0x0f, static_cast<u8>(0x80 | cond)});
        const u32 at = static_cast<u32>(bytes.size()); imm(0); return at;
    }

    void bind(u32 at, u32 target) { const i32 d = i32(target) - i32(at + 4); std::memcpy(bytes.data() + at, &d, 4); }
    void bind(u32 at) { bind(at, static_cast<u32>(bytes.size())); }
    void marker(u32 value) { emit({0xc7, 0x05}); imm(done); imm(value); }
};
// Two arms that load and store, joining at a third block that does too.
struct memory_diamond { program p; u32 arm{}, join{}, end{}; };
memory_diamond make_memory_diamond() {
    memory_diamond d;
    auto &p = d.p;
    p.emit({0x85, 0xd2}); const u32 to_second = p.branch(4);        // test edx,edx; jz second
    d.arm = static_cast<u32>(p.bytes.size());
    p.emit({0x8b, 0x0e, 0x83, 0xc1, 0x01, 0x89, 0x0f});                // ecx = [esi] + 1; [edi] = ecx
    const u32 to_join = p.branch(0xff);
    p.bind(to_second);
    p.emit({0x8b, 0x4e, 0x04, 0x83, 0xe9, 0x01, 0x89, 0x4f, 0x04});   // ecx = [esi+4] - 1; [edi+4] = ecx
    p.bind(to_join); d.join = static_cast<u32>(p.bytes.size());
    p.emit({0x8b, 0x46, 0x08, 0x01, 0xc8, 0x89, 0x47, 0x08});         // [edi+8] = [esi+8] + ecx
    p.marker(1);
    d.end = static_cast<u32>(p.bytes.size());
    p.emit({0xeb, 0xfe});
    return d;
}

// A diamond joining at a D3D-style wait: poll [esi] until it is nonzero, then store the arm's ECX.
struct wait_diamond { program p; u32 head{}, end{}; };
wait_diamond make_wait_diamond() {
    wait_diamond w;
    auto &p = w.p;
    p.emit({0x85, 0xd2}); const u32 to_second = p.branch(4);
    p.emit({0xb9}); p.imm(1); const u32 to_join = p.branch(0xff);
    p.bind(to_second); p.emit({0xb9}); p.imm(2);
    p.bind(to_join); w.head = static_cast<u32>(p.bytes.size());
    p.emit({0x8b, 0x06, 0x85, 0xc0}); const u32 back = p.branch(4);  // mov eax,[esi]; test; jz head
    p.bind(back, w.head);
    p.emit({0x89, 0x0f}); p.marker(1);                                // [edi] = ecx
    w.end = static_cast<u32>(p.bytes.size());
    p.emit({0xeb, 0xfe});
    return w;
}

program make_limit_exit() {
    program p;
    p.emit({0x85, 0xd2}); const u32 taken = p.branch(4);              // test edx,edx; jz beyond
    p.bind(taken, beyond - limit_entry);
    p.marker(1); p.emit({0xeb, 0xfe});
    return p;
}

struct context { PC::core *pc; bool native; u32 cases{}, failures{}, regions{}, idles{}; };
void run_slice(PC::core &pc) {
    // A fresh deadline: no device event carries a previous case's time into this one.
    pc.scheduler.clear();
    pc.scheduler.cycles_left_to_run = 0;
    pc.scheduler.only_add_abs(pc.clock.master_cycles + 200000, 0, nullptr, [](void *, u64, u64, u32) {}, nullptr);
    pc.scheduler.run_for_cycles<false, scheduler_execution::bus_cpu_split>(200000);
}

int payload(void *ptr) {
    auto &c = *static_cast<context *>(ptr);
    auto &pc = *c.pc;
    const auto diamond = make_memory_diamond();
    const auto wait = make_wait_diamond();
    const auto limit_exit = make_limit_exit();
    std::memcpy(pc.ram_at(limit_entry), limit_exit.bytes.data(), limit_exit.bytes.size());
    // Each setting decodes its own copies: the CI owner's region shape is decided at its first decode.
    // Phases: flat CS without supervisor memory, flat with it, then a limited CS with it.
    for (u32 phase = 0; phase < 3; ++phase) {
        const u32 supervisor = phase != 0;
        const bool limited = phase == 2;
        if (limited) {
            // The descriptor too: #GP's gate reloads CS from it. Limit 0x1f pages, granular.
            const u64 limited_code = 0x00c09a000000001full;
            std::memcpy(pc.ram_at(gdt + 8), &limited_code, 8);
        }
        pc.cpu.visit([&](auto &cpu) {
            cpu.set_wait_loops_idle(true);
            cpu.set_region_supervisor_memory(supervisor != 0);
            if (limited) {
                cpu.segd[X86::SEG_CS].limit = cs_limit;
                cpu.segd[X86::SEG_CS].flat = false;
                cpu.native_mask_refresh();
            }
        });
        const u32 diamond_entry = code + phase * 0x1000, wait_entry = diamond_entry + 0x800;
        std::memcpy(pc.ram_at(diamond_entry), diamond.p.bytes.data(), diamond.p.bytes.size());
        std::memcpy(pc.ram_at(wait_entry), wait.p.bytes.data(), wait.p.bytes.size());
        for (u32 edge = 0; edge < 2; ++edge)
        for (u32 repeat = 0; repeat < 3; ++repeat) {
            // The memory diamond: right results, and a region only where memory may join it.
            put32(pc, input, 40); put32(pc, input + 4, 50); put32(pc, input + 8, 7);
            for (u32 n = 0; n < 3; ++n) put32(pc, output + 4 * n, 0xa5a5a5a5);
            put32(pc, done, 0);
            pc.cpu.visit([&](auto &cpu) {
                cpu.regs.EIP = diamond_entry; cpu.regs.EDX = edge; cpu.regs.ESI = input; cpu.regs.EDI = output;
                cpu.regs.ECX = 0x12345678; cpu.regs.EAX = 0x9abcdef0;
            });
            run_slice(pc);
            const u32 ecx = edge ? 41 : 49; // EDX zero takes the second arm
            pc.cpu.visit([&](auto &cpu) {
                const auto pcs = X86::cpl0_region_pcs(cpu, diamond_entry);
                const bool region = !pcs.empty();
                const bool shape = !c.native || repeat == 0 || region == (supervisor != 0);
                const bool state = cpu.regs.EIP == diamond_entry + diamond.end && cpu.regs.ECX == ecx &&
                    cpu.regs.EAX == 7 + ecx && get32(pc, done) == 1 &&
                    get32(pc, output + (edge ? 0 : 4)) == ecx && get32(pc, output + (edge ? 4 : 0)) == 0xa5a5a5a5 &&
                    get32(pc, output + 8) == 7 + ecx;
                ++c.cases; c.regions += region;
                if (!(state && shape) && c.failures++ < 12)
                    std::printf("FAIL memory diamond supervisor=%u edge=%u repeat=%u region=%u state=%u eip=%x/%x "
                                "ecx=%x eax=%x done=%u out=%08x/%08x/%08x\n", supervisor, edge, repeat, region, state,
                                cpu.regs.EIP, diamond_entry + diamond.end, cpu.regs.ECX, cpu.regs.EAX,
                                get32(pc, done), get32(pc, output), get32(pc, output + 4), get32(pc, output + 8));
            });
            // The wait diamond: while [esi] is zero the CPU stays in the loop, which (native) idles
            // as a linear owner, outside the region the diamond forms; once set, it completes.
            put32(pc, input, 0); put32(pc, output, 0xa5a5a5a5); put32(pc, done, 0);
            u64 idles_before = 0;
            pc.cpu.visit([&](auto &cpu) {
                cpu.regs.EIP = wait_entry; cpu.regs.EDX = edge; cpu.regs.ESI = input; cpu.regs.EDI = output;
                cpu.regs.ECX = 0x12345678;
                idles_before = cpu.wait_idles;
            });
            run_slice(pc);
            pc.cpu.visit([&](auto &cpu) {
                const auto pcs = X86::cpl0_region_pcs(cpu, wait_entry);
                const bool region = !pcs.empty();
                const bool loop_inside = std::find(pcs.begin(), pcs.end(), wait_entry + wait.head) != pcs.end();
                const bool idled = cpu.wait_idles > idles_before;
                const bool shape = !c.native || repeat == 0 || (region && !loop_inside && idled);
                const bool waiting = cpu.regs.EIP >= wait_entry + wait.head &&
                    cpu.regs.EIP < wait_entry + wait.head + 6 && get32(pc, done) == 0 &&
                    get32(pc, output) == 0xa5a5a5a5;
                ++c.cases; c.idles += idled;
                if (!(waiting && shape) && c.failures++ < 12)
                    std::printf("FAIL wait diamond supervisor=%u edge=%u repeat=%u region=%u loop_inside=%u idled=%u "
                                "eip=%x head=%x done=%u\n", supervisor, edge, repeat, region, loop_inside, idled,
                                cpu.regs.EIP, wait_entry + wait.head, get32(pc, done));
            });
            put32(pc, input, 1);
            run_slice(pc);
            pc.cpu.visit([&](auto &cpu) {
                const bool state = cpu.regs.EIP == wait_entry + wait.end && get32(pc, done) == 1 &&
                    get32(pc, output) == (edge ? 1u : 2u) && cpu.regs.EAX == 1;
                ++c.cases;
                if (!state && c.failures++ < 12)
                    std::printf("FAIL wait diamond release supervisor=%u edge=%u repeat=%u eip=%x/%x done=%u out=%x\n",
                                supervisor, edge, repeat, cpu.regs.EIP, wait_entry + wait.end, get32(pc, done),
                                get32(pc, output));
            });
            if (!limited) continue;
            // An edge leaving the graph past CS's limit: #GP(0) at the branch, before it retires.
            put32(pc, done, 0); put32(pc, done + 4, 0);
            pc.cpu.visit([&](auto &cpu) {
                cpu.regs.EIP = limit_entry; cpu.regs.EDX = edge; cpu.regs.ESP = stack;
            });
            run_slice(pc);
            pc.cpu.visit([&](auto &cpu) {
                const auto pcs = X86::cpl0_region_pcs(cpu, limit_entry);
                const bool region = !pcs.empty();
                const bool shape = !c.native || repeat == 0 || region;
                const bool state = edge
                    ? get32(pc, done) == 1 && cpu.regs.EIP == limit_entry + 2 + 6 + 10 && cpu.regs.ESP == stack
                    : get32(pc, done) == 3 && get32(pc, done + 4) == 13 && cpu.regs.ESP == stack - 16 &&
                      get32(pc, stack - 16) == 0 && get32(pc, stack - 12) == limit_entry + 2;
                ++c.cases;
                if (!(state && shape) && c.failures++ < 12)
                    std::printf("FAIL limit exit edge=%u repeat=%u region=%u done=%u/%u eip=%x esp=%x fault-ip=%x\n", edge,
                                repeat, region, get32(pc, done), get32(pc, done + 4), cpu.regs.EIP, cpu.regs.ESP,
                                get32(pc, stack - 12));
            });
        }
    }
    return c.failures ? 1 : 0;
}

int run(bool native) {
    system_config cfg{};
    cfg.pc_execution.native = native;
    cfg.pc_execution.asynchronous = false;
    cfg.pc_execution.hot_threshold = 0;
    cfg.pc_execution.duration_divisor = 2200;
    cfg.pc_cpu = i32(PC::cpu_kind::pentium3); cfg.pc_bios = 1; cfg.pc_ram_mb = 16; cfg.pc_cpu_mhz = 400;
    auto *machine = new PC::core(cfg); auto &pc = *machine; pc.reset();
    pc.scheduler.run.func[1] = pc.scheduler.run.func[0];
    if (!pc.host_mmu_enabled || !el1::install_pc_memory()) return 4;
    put32(pc, pd, pt | 7); for (u32 n = 0; n < 1024; ++n) put32(pc, pt + n * 4, (n << 12) | 0x67);
    const u64 code_descriptor = 0x00cf9a000000ffffull, data_descriptor = 0x00cf92000000ffffull;
    std::memcpy(pc.ram_at(gdt + 8), &code_descriptor, 8); std::memcpy(pc.ram_at(gdt + 16), &data_descriptor, 8);
    // #GP's handler records its vector and stops (a CPL 0 interrupt gate: no stack switch).
    const u32 handler = 0x8000 + 13 * 32;
    const u64 gate = u64(handler & 0xffff) | (u64{0x08} << 16) | (u64{0x8e} << 40) | (u64(handler >> 16) << 48);
    std::memcpy(pc.ram_at(idt + 13 * 8), &gate, 8);
    program gp; gp.marker(3); gp.emit({0xc7, 0x05}); gp.imm(done + 4); gp.imm(13); gp.emit({0xeb, 0xfe});
    std::memcpy(pc.ram_at(handler), gp.bytes.data(), gp.bytes.size());
    pc.cpu.visit([&](auto &cpu) {
        cpu.regs = X86::REGS{}; cpu.regs.CR3 = pd; cpu.regs.CR0 = 0x80000001; cpu.regs.CR4 = 0x600;
        cpu.regs.GDTR.base = gdt; cpu.regs.GDTR.limit = 0x17;
        cpu.regs.IDTR.base = idt; cpu.regs.IDTR.limit = 0x7ff;
        cpu.regs.CS = 0x08; cpu.regs.SS = cpu.regs.DS = cpu.regs.ES = cpu.regs.FS = cpu.regs.GS = 0x10;
        cpu.regs.ESP = stack;
        for (u32 n = 0; n < 6; ++n) {
            auto &d = cpu.segd[n];
            d.base = 0; d.limit = 0xffffffff; d.db = d.wr = d.valid = d.flat = d.flat_write = true; d.pl = 0;
        }
        cpu.native_mask_refresh();
    });
    context c{&pc, native};
    X86::host_mmu::flush();
    const int status = el1::enter(payload, &c);
    std::printf("CFG CPL0 tier=%s cases=%u regions=%u idles=%u failures=%u\n", native ? "native" : "ci", c.cases,
                c.regions, c.idles, c.failures);
    const bool shutdown = el1::shutdown(); el1::remove_pc_memory(); delete machine;
    return status || !shutdown ? 1 : 0;
}
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    const std::string tier = argv[1];
    if (tier != "ci" && tier != "native") return 2;
    if (!el1::prepare_pc_memory()) return 3;
    int result = 1;
    std::thread worker([&] { result = run(tier == "native"); });
    worker.join();
    return result;
}
