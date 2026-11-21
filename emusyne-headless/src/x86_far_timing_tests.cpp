// Decode-only timing checks for far transfer cells; no guest execution or EL1.
#include "component/cpu/x86/x86.h"
#include <array>
#include <cstdio>
#include <initializer_list>

namespace X86 {
template<variants V> struct x86_region_test_access {
    struct memory { std::array<u8, 4096> bytes{}; };
    static u8 read(void *p, u32 physical) {
        const auto &m = *static_cast<const memory *>(p);
        return physical < m.bytes.size() ? m.bytes[physical] : 0xff;
    }

    static u32 cost(core<V> &cpu, bool mode32, std::initializer_list<u8> code,
                    u8 expected_length, const char *label, unsigned &failures) {
        memory m;
        constexpr u32 start = 0x100;
        u32 i = 0;
        for (u8 b : code) m.bytes[start + i++] = b;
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
        if (!decoded || cell.length != expected_length) {
            std::fprintf(stderr, "%s: decode/length failed (got %u)\n", label, cell.length);
            ++failures;
        }
        const u32 modeled = cell.modeled_cycles;
        cpu.bus_ptr = nullptr;
        cpu.read8 = nullptr;
        return modeled;
    }
};
} // namespace X86

namespace {
unsigned failures{};
void expect(const char *name, u32 actual, u32 wanted) {
    if (actual != wanted) {
        std::fprintf(stderr, "%s: got %u, expected %u\n", name, actual, wanted);
        ++failures;
    }
}

template<X86::variants V> void check_model(bool p6) {
    X86::core<V> cpu;
    using access = X86::x86_region_test_access<V>;
    for (bool mode32 : {false, true}) {
        const u32 call = mode32
            ? access::cost(cpu, true, {0x9a,0,0x10,0,0,0,0xf0}, 7, "CALL 9A/32", failures)
            : access::cost(cpu, false, {0x9a,0,0x10,0,0xf0}, 5, "CALL 9A/16", failures);
        const u32 far_mem = access::cost(cpu, mode32,
            {0xff, mode32 ? u8(0x18) : u8(0x1f)}, 2, "CALL FF/3", failures);
        const u32 ret = access::cost(cpu, mode32, {0xcb}, 1, "RETF CB", failures);
        const u32 ret_imm = access::cost(cpu, mode32, {0xca,4,0}, 3, "RETF CA", failures);
        const u32 near_call = mode32
            ? access::cost(cpu, true, {0xe8,0,0,0,0}, 5, "near CALL", failures)
            : access::cost(cpu, false, {0xe8,0,0}, 3, "near CALL", failures);
        const u32 near_ret = access::cost(cpu, mode32, {0xc3}, 1, "near RET", failures);
        const u32 near_mem = access::cost(cpu, mode32,
            {0xff, mode32 ? u8(0x10) : u8(0x17)}, 2, "near CALL FF/2", failures);
        const u32 mov_imm = mode32
            ? access::cost(cpu, true, {0xb8,1,0,0,0}, 5, "MOV imm", failures)
            : access::cost(cpu, false, {0xb8,1,0}, 3, "MOV imm", failures);
        expect("far CALL immediate", call, 4);
        expect("far CALL memory", far_mem, 4);
        expect("RETF plain", ret, 4);
        expect("RETF immediate", ret_imm, 4);
        expect("near CALL unchanged", near_call, 2);
        expect("near RET unchanged", near_ret, p6 ? 2 : 3);
        expect("near indirect CALL unchanged", near_mem, 2);
        // Summing mixed decoded instruction costs exposes zero far transfers
        // even when an all-zero block could receive a one-cycle fallback.
        expect("mixed decoded instruction costs", mov_imm + call + ret,
               1 + 4 + 4);
    }
    cpu.instruction_tick_scale = 2;
    expect("construction-time scale", access::cost(cpu, false,
           {0x9a,0,0x10,0,0xf0}, 5, "scaled CALL", failures), 8);
}
} // namespace

int main() {
    check_model<X86::v80586>(false);
    check_model<X86::v80686_p2>(true);
    check_model<X86::v80686_p3>(true);
    std::printf("x86 far timing: %u failures\n", failures);
    return failures ? 1 : 0;
}
