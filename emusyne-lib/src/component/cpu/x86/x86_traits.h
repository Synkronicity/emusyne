#pragma once

#include "helpers/int.h"

namespace X86 {

enum variants {
    v8086 = 1,
    v80286 = 3,
    v80386,
    v80486,
    v80586,
    v80686_p2,
    v80686_p3,
};

// The one-byte opcodes a ModRM byte follows. On the 8086, 60-6F and C0/C1 are aliases
// that take none.
constexpr bool opcode_takes_modrm(u32 op) {
    if (op < 0x40 && (op & 7) < 4) return true; // ALU r/m,r and r,r/m forms 0-3
    if (op >= 0x80 && op <= 0x8F) return true; // grp1, test, xchg, mov, lea, mov seg, pop
    if (op == 0x62 || op == 0x63 || op == 0x69 || op == 0x6B) return true; // bound/arpl/imul-imm
    if (op == 0xC0 || op == 0xC1 || op == 0xC4 || op == 0xC5 || op == 0xC6 || op == 0xC7) return true;
    if (op == 0xD0 || op == 0xD1 || op == 0xD2 || op == 0xD3) return true;
    if (op >= 0xD8 && op <= 0xDF) return true; // esc
    return op == 0xF6 || op == 0xF7 || op == 0xFE || op == 0xFF;
}

// The hint NOPs: 0F 1F is the multi-byte NOP Ev, family 6 on, and 0F 19-0F 1E the reserved
// NOPs beside it; each decodes its ModR/M and never touches the operand. Compilers pad with them,
// 66 2E 0F 1F 84 00 00 00 00 00, so a P6 runs them where a P5 raises #UD.
constexpr bool p6_hint_nop_0f(u8 op) {
    return op >= 0x19 && op <= 0x1F;
}

constexpr bool p6_integer_0f(u8 op) {
    return op == 0x0B || op == 0x30 || op == 0x32 || op == 0x33 ||
           op == 0x34 || op == 0x35 || (op >= 0x40 && op <= 0x4F) || p6_hint_nop_0f(op);
}

constexpr bool p6_x87_register(u8 primary, u8 modrm) {
    return (primary == 0xDA && modrm >= 0xC0 && modrm <= 0xDF) ||
           (primary == 0xDB && modrm >= 0xC0 && modrm <= 0xDF) ||
           (primary == 0xDB && modrm >= 0xE8 && modrm <= 0xF7) ||
           (primary == 0xDF && modrm >= 0xE8 && modrm <= 0xF7);
}

constexpr bool original_mmx_modrm_0f(u8 op) {
    return (op >= 0x60 && op <= 0x6B) || op == 0x6E || op == 0x6F ||
           (op >= 0x71 && op <= 0x76) || op == 0x7E || op == 0x7F ||
           op == 0xD1 || op == 0xD2 || op == 0xD3 || op == 0xD5 ||
           op == 0xD8 || op == 0xD9 || op == 0xDB || op == 0xDC ||
           op == 0xDD || op == 0xDF || op == 0xE1 || op == 0xE2 ||
           op == 0xE5 || op == 0xE8 || op == 0xE9 || op == 0xEB ||
           op == 0xEC || op == 0xED || op == 0xEF || op == 0xF1 ||
           op == 0xF2 || op == 0xF3 || op == 0xF5 ||
           (op >= 0xF8 && op <= 0xFA) || (op >= 0xFC && op <= 0xFE);
}

constexpr bool ci_specialized_mmx_0f(u8 op) {
    return op == 0x61 || op == 0x62 || op == 0x69 || op == 0x6B ||
           op == 0x6E || op == 0x6F || op == 0x72 || op == 0x7F ||
           op == 0xDB || op == 0xE5 || op == 0xED || op == 0xF5 ||
           op == 0xFD || op == 0xFE;
}

constexpr bool original_mmx_0f(u8 op) {
    return op == 0x77 || original_mmx_modrm_0f(op); // EMMS is the lone no-ModR/M form.
}

constexpr bool katmai_mmx_0f(u8 op) {
    return op == 0x70 || op == 0xC4 || op == 0xC5 || op == 0xD7 ||
           op == 0xDA || op == 0xDE || op == 0xE0 || op == 0xE3 ||
           op == 0xE4 || op == 0xE7 || op == 0xEA || op == 0xEE ||
           op == 0xF6 || op == 0xF7;
}

constexpr bool katmai_xmm_0f(u8 op) {
    return (op >= 0x10 && op <= 0x18) || (op >= 0x28 && op <= 0x2F) ||
           (op >= 0x50 && op <= 0x59) || (op >= 0x5C && op <= 0x5F) ||
           op == 0xC2 || op == 0xC6;
}

constexpr bool katmai_simd_0f(u8 op) {
    return op == 0xAE || katmai_mmx_0f(op) || katmai_xmm_0f(op);
}

template<variants V>
struct cpu_traits;

template<>
struct cpu_traits<v8086> {
    static constexpr bool shift_count_unmasked = true; // CL shift counts not masked to 31 (186+ masks)
    static constexpr bool byte_shift_carry_recirc = false; // 386-only undefined CF result for byte counts >8
    static constexpr bool dshift16_p6_wrap = false; // P6 changes undefined SHLD/SHRD word counts 17..31
    static constexpr bool microcode_bcd = true; // exact DAA/DAS: 0x9F/0x99 threshold, OF matrices
    static constexpr bool microcode_div = true; // CORD/NEGATE division flags + REP-negation quirk
    static constexpr bool isa186 = false; // 60-6F/C0-C1/C8-C9 are real instructions, not aliases
    static constexpr bool isa286 = false; // 0F escape, #UD, faults push faulting IP
    static constexpr bool word_ffff_gp = false; // 286 only: word access spanning offset FFFF pre-faults #GP
    static constexpr bool push_sp_original = false; // 286+: PUSH SP pushes pre-decrement value
    static constexpr bool flags_top_zero = false; // 286 real mode: FLAGS bits 12-15 read 0 (808x: read 1)
    static constexpr bool isa386 = false; // 32-bit registers/operands, 0F extended set, segment-limit faults
    static constexpr bool isa486 = false; // BSWAP/CMPXCHG/XADD/INVLPG/WBINVD/CPUID, #AC, CR0 cache+AM bits
    static constexpr bool isa586 = false; // RDTSC, CMPXCHG8B, CR4
    static constexpr bool isa686 = false; // CMOV, FCMOV/FCOMI, UD2 and P6 system behavior
    static constexpr bool isa_mmx = false; // complete original MMX instruction set/state alias
    static constexpr bool isa_fxsr = false; // FXSAVE/FXRSTOR and CR4.OSFXSR
    static constexpr bool isa_pse = false; // 4 MiB pages, 32-bit physical bus
    static constexpr bool isa_pat = false; // Page Attribute Table (Pentium III)
    static constexpr bool isa_sse = false; // original Katmai SSE and MXCSR
    static constexpr bool timing_p5 = false;
    static constexpr bool timing_p6 = false;
    static constexpr bool native_tier = false;
    static constexpr u32 addr_mask = 0xFFFFF; // 20-bit bus with 1MB wrap
    static constexpr u16 fmask16 = 0x0FD5; // settable low-16 flag bits (no IOPL/NT)
    static constexpr u16 ffixed16 = 0xF002; // bits forced high (bit1 always; 12-15 on 808x)
    // PUSHFD/POPFD image. RF (16) and VM (17) are never pushed and never popped; the 486 adds
    // AC (18) and ID (21).
    static constexpr u32 eflags_mask32 = 0x00007FD5;
    // CR0 bits this generation implements. 386: PE/MP/EM/TS/ET/PG. The 486 adds NE (5),
    // WP (16), AM (18), and the NW/CD cache controls (29/30).
    static constexpr u32 cr0_mask = 0x8000001Fu;
};

template<>
struct cpu_traits<v80286> : cpu_traits<v8086> {
    static constexpr bool shift_count_unmasked = false;
    static constexpr bool isa186 = true;
    static constexpr bool isa286 = true;
    static constexpr bool word_ffff_gp = true;
    static constexpr bool push_sp_original = true;
    static constexpr bool flags_top_zero = true;
    static constexpr u32 addr_mask = 0xFFFFFF; // 24-bit bus, no 1MB wrap (A20 is a board hack)
    static constexpr u16 ffixed16 = 0x0002;
};

template<>
struct cpu_traits<v80386> : cpu_traits<v80286> {
    static constexpr bool isa386 = true;
    static constexpr bool byte_shift_carry_recirc = true;
    static constexpr bool word_ffff_gp = false; // segment-limit check takes over: #GP/#SS
    static constexpr bool flags_top_zero = false; // 386 real mode: IOPL/NT are live
    static constexpr u32 addr_mask = 0xFFFFFFFF; // segmentation produces a 32-bit linear address; paging follows
    static constexpr u16 fmask16 = 0x7FD5;
};

// SL-enhanced 486, DX4 class: the late steppings that carry CPUID and the ID flag, which is the
// configuration Windows 98 expects to find. An early 486DX has the same instruction set minus
// CPUID.
template<>
struct cpu_traits<v80486> : cpu_traits<v80386> {
    static constexpr bool isa486 = true;
    static constexpr bool byte_shift_carry_recirc = false;
    // Counts 17..31 are architecturally undefined; 386/P5: source-repeat behavior.
    static constexpr bool dshift16_p6_wrap = false;
    static constexpr u32 eflags_mask32 = 0x00247FD5; // adds AC (18) and ID (21)
    static constexpr u32 cr0_mask = 0xE005003Fu; // adds NE (5), WP (16), AM (18), NW/CD (29/30)
};

// The original Pentium, P5, family 5 model 2: a P54C. The instruction-set delta over the 486 is
// small: RDTSC, CMPXCHG8B, and CR4.
template<>
struct cpu_traits<v80586> : cpu_traits<v80486> {
    static constexpr bool isa586 = true;
    static constexpr bool isa_pse = true;
    static constexpr bool native_tier = true;
#if defined(PC_P5_P6_TIMING_EXPERIMENT)
    static constexpr bool timing_p5 = false;
    static constexpr bool timing_p6 = true;
#else
    static constexpr bool timing_p5 = true;
    static constexpr bool timing_p6 = false;
#endif
};

// Deschutes implements the complete P6 integer/x87 delta and original MMX. Katmai/Coppermine adds
// the original SSE ISA and FX state. CPUID remains a promise: the corresponding bits are published
// only by these profiles, whose handlers, state, faults, cached execution, and native-block path
// are all built from these same compile-time traits.
template<>
struct cpu_traits<v80686_p2> : cpu_traits<v80586> {
    static constexpr bool isa686 = true;
    static constexpr bool dshift16_p6_wrap = true;
    static constexpr bool isa_mmx = true;
    static constexpr bool isa_fxsr = true;
    static constexpr bool timing_p5 = false;
    static constexpr bool timing_p6 = true;
};

template<>
struct cpu_traits<v80686_p3> : cpu_traits<v80686_p2> {
    static constexpr bool isa_pat = true;
    static constexpr bool isa_sse = true;
};

// P3: desktop Coppermine cache geometry. PSN is disabled, so leaf 0 names leaf 2 the highest (a console reads 2);
// leaf 3 still reads 0. Xbox: its 128 KiB L2.
struct cpuid_result { u32 eax, ebx, ecx, edx; };
template<variants V> constexpr cpuid_result cpuid_leaf(u32 leaf, bool xbox = false) {
    using T = cpu_traits<V>;
    if (leaf == 0) return {V == v80686_p3 ? 2u : 1u, 0x756e6547, 0x6c65746e, 0x49656e69};
    if constexpr (V == v80686_p3) {
        if (leaf == 2) return {0x03020101, 0, 0, xbox ? 0x0c040841u : 0x0c040882u};
        if (leaf != 1) return {0, 0, 0, 0};
    }
    constexpr u32 signature = V == v80686_p3 ? 0x680 : V == v80686_p2 ? 0x650 : T::isa586                                                   ? 0x520 : 0x480;
    constexpr u32 features = 1u | (T::isa586 ? 0x110u : 0u) | (T::isa_pse ? 8u : 0u) | (T::isa686 ? 0x9820u : 0u) |
        (T::isa_pat ? (1u << 16) : 0u) | (T::isa_mmx ? (1u << 23) : 0u) | (T::isa_fxsr ? (1u << 24) : 0u) | (T::isa_sse ? (1u << 25) : 0u);
    return {signature, V == v80686_p3 && !xbox ? 2u : 0u, 0, features};
}

// Rounded-up reciprocal throughput from Agner Fog's Pentium III column.
constexpr u32 pentium3_simd_cycles(u8 op, u8 modrm, bool memory, bool scalar) {
    if (op == 0xae) {
        const u32 sub = (modrm >> 3) & 7;
        return sub == 0 ? 62 : sub == 1 ? 68 : sub == 2                  ? 15 : sub == 3                  ? 9 : 6;
    }
    if (katmai_mmx_0f(op)) return op == 0xf6 || op == 0xf7 ? 2 : 1;
    switch (op) {
        case 0x10: case 0x11: return scalar || !memory ? 1 : 4;
        case 0x28: case 0x29: return memory ? 2 : 1;
        case 0x2b: return 2;
        case 0x14: case 0x15: case 0xc6: return 2;
        case 0x2a: return scalar || memory ? 2 : 1;
        case 0x2c: case 0x2d: return scalar && memory ? 2 : 1;
        case 0x51: return scalar ? 28 : 56;
        case 0x5e: return scalar ? 17 : 34;
        case 0x54: case 0x55: case 0x56: case 0x57: return 2;
        case 0x52: case 0x53: case 0x58: case 0x59:
        case 0x5c: case 0x5d: case 0x5f: case 0xc2: return scalar ? 1 : 2;
        default: return 1;
    }
}

} // namespace X86
