#pragma once
#include "helpers/int.h"
#include <cstring>

namespace dc_fastmem {

struct fused_access {
    u8 op{}; // 0x80/0x81/0x83 group 1, 0x84/0x85 test r/m, r, 0xF6/0xF7 group 3, 0x00-0x3B the ALU ops between
                // r/m and a register (ADD..CMP), 0xAF imul r, r/m (0F AF)
    u8 sub{}; // modrm.reg: the group's operation; the ALU ops' operation (op >> 3)
    u8 sz{}; // operand bytes
    u64 imm{}; // the immediate, sign-extended
    u32 src{}; // test r/m, r, the ALU ops and imul: the register operand number with REX.R
    bool high_byte{}; // a byte form without REX naming AH/CH/DH/BH
    bool to_reg{}; // the ALU op r, r/m and imul: the result goes to the register, not to memory
    u32 len{};
};

inline bool decode_fused(const u8 *p0, fused_access &f) {
    const u8 *ip = p0;
    bool osz = false;
    u8 rex = 0;
    for (;;) {
        if (*ip == 0x66) {
            osz = true;
            ip++;
            continue;
        }
        if ((*ip & 0xF0) == 0x40) {
            rex = *ip;
            ip++;
            continue;
        }
        break;
    }
    const bool w = (rex & 8) != 0;
    f.op = *ip++;
    f.to_reg = false;
    const bool alu = f.op < 0x40 && (f.op & 7) < 4; // 00-03 ADD ... 38-3B CMP: r/m, r and r, r/m
    if (f.op == 0x0F) {
        if (*ip++ != 0xAF) return false;
        f.op = 0xAF; // imul r, r/m
        f.sz = w ? 8 : (osz ? 2 : 4);
        f.to_reg = true;
    } else if (alu) {
        f.sz = (f.op & 1) ? (w ? 8 : (osz ? 2 : 4)) : 1;
        f.to_reg = (f.op & 2) != 0;
    } else switch (f.op) {
        case 0x80: case 0x84: case 0xF6: f.sz = 1; break;
        case 0x81: case 0x83: case 0x85: case 0xF7: f.sz = w ? 8 : (osz ? 2 : 4); break;
        default: return false;
    }
    const u8 modrm = *ip++;
    const u8 mod = modrm >> 6, reg = (modrm >> 3) & 7, rm = modrm & 7;
    if (mod == 3) return false;
    f.sub = alu ? static_cast<u8>(f.op >> 3) : reg;
    if (rm == 4) {
        const u8 sib = *ip++;
        if (mod == 0 && (sib & 7) == 5) ip += 4;
    } else if (mod == 0 && rm == 5) ip += 4;
    if (mod == 1) ip += 1;
    else if (mod == 2) ip += 4;
    const auto imm8 = [&] {
        f.imm = static_cast<u64>(static_cast<i64>(static_cast<i8>(*ip)));
        ip += 1;
    };
    const auto imm_v = [&] {
        if (osz) {
            i16 v;
            memcpy(&v, ip, 2);
            ip += 2;
            f.imm = static_cast<u64>(static_cast<i64>(v));
        } else {
            i32 v;
            memcpy(&v, ip, 4);
            ip += 4;
            f.imm = static_cast<u64>(static_cast<i64>(v));
        }
    };
    switch (f.op) {
        case 0x80: case 0x83: imm8(); break;
        case 0x81: imm_v(); break;
        case 0xF6: if (reg <= 1) imm8(); else if (reg >= 4) return false; break; // MUL/DIV r/m8
        case 0xF7: if (reg <= 1) imm_v(); else if (reg >= 4) return false; break;
        default: // test r/m, r, the ALU ops, imul: the register operand
            f.src = reg | ((rex & 4) ? 8u : 0u);
            f.high_byte = f.sz == 1 && !rex && reg >= 4;
            if (f.high_byte) f.src = reg - 4;
            break;
    }
    f.len = static_cast<u32>(ip - p0);
    return true;
}

inline void run_fused(const fused_access &f, u64 m, u64 src, u64 flags, u64 &result, bool &writes, u64 &flags_out) {
    const u32 bits = f.sz * 8u;
    const u64 mask = bits == 64 ? ~0ull : (1ull << bits) - 1, sign = 1ull << (bits - 1);
    const bool cf_in = flags & 1u;
    m &= mask;
    u64 b = f.imm & mask;
    const bool imm_form = (f.op >= 0x80 && f.op <= 0x83) || f.op == 0xF6 || f.op == 0xF7;
    if (!imm_form) b = (f.high_byte ? src >> 8 : src) & mask;
    u64 r = 0;
    bool cf = false, of = false, af = false, logic = false, flags_change = true;
    const auto add = [&](u64 x, u64 y, u64 c) {
        r = (x + y + c) & mask;
        cf = bits == 64 ? (r < x || (c && r == x)) : (x + y + c) > mask;
        of = ((x ^ r) & (y ^ r) & sign) != 0;
        af = ((x ^ y ^ r) & 0x10) != 0;
    };
    const auto sub = [&](u64 x, u64 y, u64 c) {
        r = (x - y - c) & mask;
        cf = x < y || (c && x == y);
        of = ((x ^ y) & (x ^ r) & sign) != 0;
        af = ((x ^ y ^ r) & 0x10) != 0;
    };
    writes = false;
    if (f.op == 0x84 || f.op == 0x85) {
        r = m & b;
        logic = true;
    } else if (f.op == 0xF6 || f.op == 0xF7) {
        switch (f.sub) {
            case 0: case 1: r = m & b; logic = true; break; // TEST r/m, imm
            case 2: r = ~m & mask; writes = true; flags_change = false; break; // NOT: no flags
            default: sub(0, m, 0); cf = m != 0; writes = true; break; // NEG
        }
    } else if (f.op == 0xAF) {
        // IMUL r, r/m: the register times memory; CF = OF = the signed product does not fit (SF/ZF/PF/AF undefined)
        const auto sext = [&](u64 v) { return bits == 64 ? static_cast<i64>(v) : static_cast<i64>(v << (64 - bits)) >> (64 - bits); };
        const __int128 p = static_cast<__int128>(sext(b)) * sext(m);
        r = static_cast<u64>(p) & mask;
        cf = of = static_cast<__int128>(sext(r)) != p;
        writes = true;
    } else {
        // group 1 and the ALU ops: memory OP operand, or the register OP memory
        const u64 x = f.to_reg ? b : m, y = f.to_reg ? m : b;
        writes = f.sub != 7;
        switch (f.sub) {
            case 0: add(x, y, 0); break; // ADD
            case 1: r = x | y; logic = true; break; // OR
            case 2: add(x, y, cf_in); break; // ADC
            case 3: sub(x, y, cf_in); break; // SBB
            case 4: r = x & y; logic = true; break; // AND
            case 5: case 7: sub(x, y, 0); break; // SUB, CMP
            default: r = x ^ y; logic = true; break; // XOR
        }
    }
    result = r;
    flags_out = flags;
    if (!flags_change) return;
    if (logic) {
        cf = false;
        of = false;
        af = false;
    }
    constexpr u64 CF = 0x1, PF = 0x4, AF = 0x10, ZF = 0x40, SF = 0x80, OF = 0x800;
    flags_out &= ~(CF | PF | AF | ZF | SF | OF);
    if (cf) flags_out |= CF;
    if (!__builtin_parity(static_cast<u32>(r & 0xFF))) flags_out |= PF;
    if (af) flags_out |= AF;
    if (!r) flags_out |= ZF;
    if (r & sign) flags_out |= SF;
    if (of) flags_out |= OF;
}

// a 32-bit result zeroes the upper half, an 8- or 16-bit one keeps the rest.
inline u64 fused_reg_result(const fused_access &f, u64 old, u64 r) {
    switch (f.sz) {
        case 1: return f.high_byte ? (old & ~0xFF00ull) | ((r & 0xFF) << 8) : (old & ~0xFFull) | (r & 0xFF);
        case 2: return (old & ~0xFFFFull) | (r & 0xFFFF);
        case 4: return r & 0xFFFF'FFFFull;
        default: return r;
    }
}

} // namespace dc_fastmem
