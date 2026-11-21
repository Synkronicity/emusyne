// Pentium decode costs, shared transfer semantics and clock settlement. No PC/EL1 VM.
#include "component/cpu/x86/x86.h"
#include <array>
#include <cstdio>
#include <vector>

namespace X86 {
template<variants V> struct x86_region_test_access {
    struct memory { std::array<u8, 4096> bytes{}; };
    struct transfer_memory { std::array<u8, 65536> bytes{}; };
    static u8 read(void *context, u32 physical) {
        const auto &m = *static_cast<const memory *>(context);
        return physical < m.bytes.size() ? m.bytes[physical] : 0xff;
    }

    static u32 cost(core<V> &cpu, bool mode32, const std::vector<u8> &code,
                    const char *label, unsigned &failures) {
        memory m;
        constexpr u32 start = 0x100;
        for (size_t i = 0; i < code.size(); ++i) m.bytes[start + i] = code[i];
        cpu.bus_ptr = &m;
        cpu.read8 = &read;
        cpu.segd[SEG_CS].base = 0;
        cpu.segd[SEG_CS].limit = 0xffff'ffffu;
        cpu.segd[SEG_CS].db = mode32;
        cpu.regs.CR0 = 0;
        typename core<V>::decoded_cell_build cell{};
        std::array<u32, 15> physical{};
        std::array<u8, 15> bytes{};
        const bool decoded = cpu.decode_cached_instruction(start, cell, 0, 0,
                                                            physical, bytes, true);
        if (!decoded || cell.length != code.size()) {
            std::fprintf(stderr, "%s/%u: decode failed or length %u (wanted %zu)\n",
                         label, mode32 ? 32 : 16, cell.length, code.size());
            ++failures;
        }
        cpu.bus_ptr = nullptr;
        cpu.read8 = nullptr;
        return cell.modeled_cycles;
    }

    static void native(core<V> &cpu, bool active) { cpu.native_executing = active; }
    static u8 transfer_read(void *context, u32 physical) {
        const auto &m = *static_cast<const transfer_memory *>(context);
        return physical < m.bytes.size() ? m.bytes[physical] : 0xff;
    }

    static void transfer_write(void *context, u32 physical, u8 value) {
        auto &m = *static_cast<transfer_memory *>(context);
        if (physical < m.bytes.size()) m.bytes[physical] = value;
    }

    static void put16(transfer_memory &m, u32 at, u16 value) {
        m.bytes[at] = value;
        m.bytes[at + 1] = value >> 8;
    }

    static void put32(transfer_memory &m, u32 at, u32 value) {
        put16(m, at, value);
        put16(m, at + 2, value >> 16);
    }

    static void descriptor(transfer_memory &m, u32 at, u8 access) {
        // Flat, 32-bit segment with a 64-KiB byte limit and base zero.
        m.bytes[at + 0] = 0xff;
        m.bytes[at + 1] = 0xff;
        m.bytes[at + 2] = m.bytes[at + 3] = m.bytes[at + 4] = 0;
        m.bytes[at + 5] = access;
        m.bytes[at + 6] = 0x40;
        m.bytes[at + 7] = 0;
    }

    static void gate(transfer_memory &m, u32 at, u16 selector, u32 offset, u8 access) {
        put16(m, at, offset);
        put16(m, at + 2, selector);
        m.bytes[at + 4] = 0;
        m.bytes[at + 5] = access;
        put16(m, at + 6, offset >> 16);
    }

    static void attach(core<V> &cpu, transfer_memory &m) {
        cpu.bus_ptr = &m;
        cpu.read8 = &transfer_read;
        cpu.write8 = &transfer_write;
        cpu.regs = REGS{};
        cpu.regs.F.unpack(2);
        cpu.regs.EIP = 0x100;
        cpu.regs.ESP = 0xf00;
        cpu.regs.CS = 0;
        cpu.regs.SS = 0;
        cpu.regs.CR0 = 0;
        for (auto &seg : cpu.segd) {
            seg.base = 0;
            seg.limit = 0xffff;
            seg.db = true;
            seg.wr = seg.valid = true;
            seg.ed = false;
            seg.pl = 0;
        }
    }

    static void protected_mode(core<V> &cpu, transfer_memory &m) {
        attach(cpu, m);
        descriptor(m, 0x1008, 0x9a); // ring-0 code selector 08
        descriptor(m, 0x1010, 0x92); // ring-0 stack selector 10
        cpu.regs.CS = 0x08;
        cpu.regs.SS = 0x10;
        cpu.regs.CR0 = 1;
        cpu.regs.GDTR.base = 0x1000;
        cpu.regs.GDTR.limit = 0x3f;
        cpu.regs.IDTR.base = 0x2000;
        cpu.regs.IDTR.limit = 0x1ff;
    }

    static u32 real_into(core<V> &cpu, transfer_memory &m, bool overflow) {
        attach(cpu, m);
        cpu.segd[SEG_CS].db = false;
        cpu.segd[SEG_SS].db = false;
        put16(m, 4 * 4, 0x300); // IVT vector 4
        put16(m, 4 * 4 + 2, 0);
        cpu.regs.F.OF = overflow;
        cpu.d.osize32 = false;
        core<V>::ins_into(&cpu);
        return cpu.take_standalone_bus_wait(3);
    }

    static u32 pm_int_same(core<V> &cpu, transfer_memory &m) {
        protected_mode(cpu, m);
        gate(m, 0x2000 + 0x20 * 8, 0x08, 0x300, 0x8e);
        cpu.do_interrupt(0x20, -1, true);
        return cpu.take_standalone_bus_wait(17);
    }

    static u32 pm_gate_call_same(core<V> &cpu, transfer_memory &m) {
        protected_mode(cpu, m);
        gate(m, 0x1018, 0x08, 0x350, 0x8c);
        cpu.d.osize32 = true;
        cpu.far_transfer(0x18, 0, true, 0x107);
        return cpu.take_standalone_bus_wait(4);
    }
};
} // namespace X86

namespace {
using Bytes = std::vector<u8>;
struct sample {
    const char *name;
    Bytes code16;
    Bytes code32{}; // Omitted when the same encoding applies to both modes.
    const Bytes &code(bool mode32) const {
        return mode32 && !code32.empty() ? code32 : code16;
    }
};

// One architectural encoding for every one of the 39 primary and 16 two-byte
// all-zero families, plus FF /5. The group cases use valid ModRM subfunctions
// and memory forms where the instruction requires memory.
const std::vector<sample> missing_families = {
    {"PUSH ES", {0x06}}, {"POP ES", {0x07}}, {"PUSH CS", {0x0e}},
    {"PUSH SS", {0x16}}, {"POP SS", {0x17}},
    {"PUSH DS", {0x1e}}, {"POP DS", {0x1f}},
    {"DAA", {0x27}}, {"DAS", {0x2f}}, {"AAA", {0x37}}, {"AAS", {0x3f}},
    {"PUSHA", {0x60}}, {"POPA", {0x61}},
    {"BOUND memory", {0x62, 0x00}}, {"ARPL register", {0x63, 0xc0}},
    {"INSB", {0x6c}}, {"INSW/INSD", {0x6d}},
    {"OUTSB", {0x6e}}, {"OUTSW/OUTSD", {0x6f}},
    {"MOV DS,AX/EAX", {0x8e, 0xd8}},
    {"WAIT", {0x9b}}, {"PUSHF", {0x9c}}, {"POPF", {0x9d}},
    {"SAHF", {0x9e}}, {"LAHF", {0x9f}},
    {"TEST AL,imm8", {0xa8, 0x5a}},
    {"TEST AX/EAX,imm", {0xa9, 0x34, 0x12}, {0xa9, 0x78, 0x56, 0x34, 0x12}},
    {"LES memory", {0xc4, 0x00}}, {"LDS memory", {0xc5, 0x00}},
    {"ENTER", {0xc8, 0x00, 0x00, 0x00}},
    {"INT3", {0xcc}}, {"INT imm8", {0xcd, 0x20}},
    {"INTO", {0xce}}, {"IRET", {0xcf}},
    {"AAM", {0xd4, 0x0a}}, {"AAD", {0xd5, 0x0a}},
    {"SALC", {0xd6}}, {"XLAT", {0xd7}},
    {"JMP far immediate", {0xea, 0x00, 0x10, 0x00, 0xf0},
                          {0xea, 0x00, 0x10, 0x00, 0x00, 0x00, 0xf0}},
    {"JMP far memory FF/5", {0xff, 0x28}},
    {"SLDT register", {0x0f, 0x00, 0xc0}},
    {"SGDT memory", {0x0f, 0x01, 0x00}},
    {"LAR register", {0x0f, 0x02, 0xc0}},
    {"LSL register", {0x0f, 0x03, 0xc0}},
    {"CLTS", {0x0f, 0x06}},
    {"MOV EAX,CR0", {0x0f, 0x20, 0xc0}},
    {"MOV EAX,DR0", {0x0f, 0x21, 0xc0}},
    {"MOV CR0,EAX", {0x0f, 0x22, 0xc0}},
    {"MOV DR0,EAX", {0x0f, 0x23, 0xc0}},
    {"PUSH FS", {0x0f, 0xa0}}, {"POP FS", {0x0f, 0xa1}},
    {"PUSH GS", {0x0f, 0xa8}}, {"POP GS", {0x0f, 0xa9}},
    {"LSS memory", {0x0f, 0xb2, 0x00}},
    {"LFS memory", {0x0f, 0xb4, 0x00}},
    {"LGS memory", {0x0f, 0xb5, 0x00}},
};

// Independently sourced fixed bases. INT3 includes its extra 44 ticks over
// the 17-tick real-mode INT transfer. Mode/gate and exception deltas are
// runtime behavior and have separate tests.
const std::vector<sample> fixed_cases = {
    {"TEST AL,imm8", {0xa8, 1}},
    {"PUSH DS", {0x1e}}, {"POP DS", {0x1f}},
    {"MOV DS,AX/EAX", {0x8e, 0xd8}},
    {"MOV DS,[BX+SI]/[EAX]", {0x8e, 0x18}},
    {"ENTER nesting 0", {0xc8, 0x00, 0x00, 0x00}},
    {"ENTER nesting 3", {0xc8, 0x00, 0x00, 0x03}},
    {"ENTER nesting 31", {0xc8, 0x00, 0x00, 0x1f}},
    {"ENTER nesting 255 masks to 31", {0xc8, 0x00, 0x00, 0xff}},
    {"SLDT", {0x0f, 0x00, 0xc0}}, {"STR", {0x0f, 0x00, 0xc8}},
    {"LLDT", {0x0f, 0x00, 0xd0}}, {"LTR", {0x0f, 0x00, 0xd8}},
    {"VERR", {0x0f, 0x00, 0xe0}}, {"VERW", {0x0f, 0x00, 0xe8}},
    {"SGDT", {0x0f, 0x01, 0x00}}, {"SIDT", {0x0f, 0x01, 0x08}},
    {"LGDT", {0x0f, 0x01, 0x10}}, {"LIDT", {0x0f, 0x01, 0x18}},
    {"SMSW", {0x0f, 0x01, 0xe0}}, {"LMSW", {0x0f, 0x01, 0xf0}},
    {"INVLPG", {0x0f, 0x01, 0x38}},
    {"LAR", {0x0f, 0x02, 0xc0}}, {"LSL", {0x0f, 0x03, 0xc0}},
    {"CALL far immediate", {0x9a, 0x00, 0x10, 0x00, 0xf0},
                           {0x9a, 0x00, 0x10, 0x00, 0x00, 0x00, 0xf0}},
    {"CALL far memory", {0xff, 0x18}},
    {"RETF", {0xcb}}, {"RETF imm", {0xca, 0x04, 0x00}},
    {"JMP far immediate", {0xea, 0x00, 0x10, 0x00, 0xf0},
                          {0xea, 0x00, 0x10, 0x00, 0x00, 0x00, 0xf0}},
    {"JMP far memory", {0xff, 0x28}},
    {"INSB", {0x6c}}, {"OUTSB", {0x6e}},
    {"REP INSB", {0xf3, 0x6c}}, {"REP OUTSB", {0xf3, 0x6e}},
    {"INT3", {0xcc}}, {"INT imm8", {0xcd, 0x20}},
    {"INTO", {0xce}}, {"IRET", {0xcf}},
};
constexpr std::array<u32, 38> fixed_ticks = {
    1, 2, 3, 2, 5, 14, 23, 107, 107,
    4, 4, 20, 20, 20, 20,
    7, 7, 11, 11, 2, 3, 12,
    11, 10, 4, 4, 4, 4, 3, 3,
    15, 14, 8, 8, 61, 17, 3, 7,
};

unsigned failures{};
void expect_clock(const char *model, const char *scenario, const char *field,
                  u64 actual, u64 wanted) {
    if (actual != wanted) {
        std::fprintf(stderr, "%s %s %s: got %llu, expected %llu\n",
                     model, scenario, field,
                     static_cast<unsigned long long>(actual),
                     static_cast<unsigned long long>(wanted));
        ++failures;
    }
}

template<X86::variants V> void check_extra_settlement(const char *model) {
    using access = X86::x86_region_test_access<V>;
    constexpr u32 fixed = 4;
    constexpr u32 extra = 7;
    constexpr u32 scale = 3;
    constexpr u32 ticks = extra * scale;

    // A standalone step charges CPU time immediately and returns fixed plus
    // the dynamic addition to its caller exactly once.
    {
        X86::core<V> cpu;
        cpu.instruction_tick_scale = scale;
        cpu.cycles = 1000;
        cpu.charge_instruction_extra(extra);
        expect_clock(model, "standalone", "CPU", cpu.cpu_clock(), 1000 + ticks);
        expect_clock(model, "standalone", "step total",
                     cpu.take_standalone_bus_wait(fixed * scale),
                     (fixed + extra) * scale);
        expect_clock(model, "standalone", "cleared extra",
                     cpu.take_standalone_bus_wait(fixed * scale), fixed * scale);
    }
    // CI owns a live master cursor. The CPU's epoch bias follows that cursor
    // until the chain ends; materialization must not add the same delta again.
    {
        X86::core<V> cpu;
        cpu.instruction_tick_scale = scale;
        cpu.cycles = 1000;
        u64 master = 100;
        cpu.begin_scheduler_slice(&master, nullptr, UINT64_MAX);
        cpu.begin_ci_clock(&master);
        cpu.charge_instruction_extra(extra);
        expect_clock(model, "CI", "master", master, 100 + ticks);
        expect_clock(model, "CI", "CPU live", cpu.cpu_clock(), 1000 + ticks);
        expect_clock(model, "CI", "stored CPU before exit", cpu.cycles, 1000);
        cpu.end_ci_clock();
        expect_clock(model, "CI", "CPU settled", cpu.cpu_clock(), 1000 + ticks);
        cpu.end_scheduler_slice();
    }
    // Native terminal helpers update their reloadable CPU field as well as
    // the scheduler cursor. Check both fields and the final CI materialization.
    {
        X86::core<V> cpu;
        cpu.instruction_tick_scale = scale;
        cpu.cycles = 1000;
        u64 master = 100;
        cpu.begin_scheduler_slice(&master, nullptr, UINT64_MAX);
        cpu.begin_ci_clock(&master);
        access::native(cpu, true);
        cpu.charge_instruction_extra(extra);
        expect_clock(model, "native helper", "master", master, 100 + ticks);
        expect_clock(model, "native helper", "reloadable CPU", cpu.cycles, 1000 + ticks);
        expect_clock(model, "native helper", "CPU live", cpu.cpu_clock(), 1000 + ticks);
        access::native(cpu, false);
        cpu.end_ci_clock();
        expect_clock(model, "native helper", "CPU settled", cpu.cpu_clock(),
                     1000 + ticks);
        cpu.end_scheduler_slice();
    }
}

template<X86::variants V> void check_successful_transfers(const char *model) {
    using access = X86::x86_region_test_access<V>;
    {
        X86::core<V> cpu;
        typename access::transfer_memory m;
        expect_clock(model, "INTO clear", "instruction ticks",
                     access::real_into(cpu, m, false), 3);
        expect_clock(model, "INTO clear", "next EIP", cpu.regs.EIP, 0x100);
    }
    {
        X86::core<V> cpu;
        typename access::transfer_memory m;
        expect_clock(model, "INTO set", "instruction ticks",
                     access::real_into(cpu, m, true), 17);
        expect_clock(model, "INTO set", "handler EIP", cpu.regs.EIP, 0x300);
    }
    {
        X86::core<V> cpu;
        typename access::transfer_memory m;
        expect_clock(model, "PM INT same ring", "instruction ticks",
                     access::pm_int_same(cpu, m), 31);
        expect_clock(model, "PM INT same ring", "handler EIP", cpu.regs.EIP, 0x300);
    }
    {
        X86::core<V> cpu;
        typename access::transfer_memory m;
        expect_clock(model, "PM CALL gate same ring", "instruction ticks",
                     access::pm_gate_call_same(cpu, m), 22);
        expect_clock(model, "PM CALL gate same ring", "target EIP", cpu.regs.EIP,
                     0x350);
    }
}

template<X86::variants V> void check_model(const char *model) {
    using access = X86::x86_region_test_access<V>;
    X86::core<V> cpu;
    for (bool mode32 : {false, true}) {
        for (const auto &s : missing_families) {
            const u32 ticks = access::cost(cpu, mode32, s.code(mode32), s.name, failures);
            if (!ticks) {
                std::fprintf(stderr, "%s/%u %s: zero decoded ticks\n",
                             model, mode32 ? 32 : 16, s.name);
                ++failures;
            }
        }
        for (size_t i = 0; i < fixed_cases.size(); ++i) {
            const auto &s = fixed_cases[i];
            const u32 ticks = access::cost(cpu, mode32, s.code(mode32), s.name, failures);
            if (ticks != fixed_ticks[i]) {
                std::fprintf(stderr, "%s/%u %s: got %u, expected %u\n",
                             model, mode32 ? 32 : 16, s.name, ticks, fixed_ticks[i]);
                ++failures;
            }
        }
        // A one-tick MOV between two cells makes an all-zero block fallback
        // unable to mask their missing charges.
        const u32 a = access::cost(cpu, mode32, {0x1e}, "PUSH DS", failures);
        const u32 b = access::cost(cpu, mode32, {0xb0, 1}, "MOV AL,1", failures);
        const u32 c = access::cost(cpu, mode32, {0xa8, 1}, "TEST AL,1", failures);
        if (a + b + c != 4) {
            std::fprintf(stderr, "%s/%u mixed cells: got %u, expected 4\n",
                         model, mode32 ? 32 : 16, a + b + c);
            ++failures;
        }
    }
    cpu.instruction_tick_scale = 3;
    const u32 scaled = access::cost(cpu, false, {0xc8, 0, 0, 3},
                                    "scaled ENTER nesting 3", failures);
    if (scaled != 69) {
        std::fprintf(stderr, "%s scaled ENTER: got %u, expected 69\n", model, scaled);
        ++failures;
    }
    check_extra_settlement<V>(model);
    check_successful_transfers<V>(model);
}
} // namespace

int main() {
    check_model<X86::v80586>("P5");
    check_model<X86::v80686_p2>("P2");
    check_model<X86::v80686_p3>("P3");
    std::printf("x86 instruction timing: %u failures\n", failures);
    return failures ? 1 : 0;
}
