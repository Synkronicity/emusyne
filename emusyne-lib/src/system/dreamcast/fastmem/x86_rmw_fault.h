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

inline bool decode_fused(const u8 *insn_start, fused_access &fused) {
    const u8 *ip = insn_start;
    bool operand_size_override = false;
    u8 rex = 0;
    for (;;) {
        if (*ip == 0x66) {
            operand_size_override = true;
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
    const bool rex_w = (rex & 8) != 0;
    fused.op = *ip++;
    fused.to_reg = false;
    const bool alu = fused.op < 0x40 && (fused.op & 7) < 4; // 00-03 ADD ... 38-3B CMP: r/m, r and r, r/m
    if (fused.op == 0x0F) {
        if (*ip++ != 0xAF) return false;
        fused.op = 0xAF; // imul r, r/m
        fused.sz = rex_w ? 8 : (operand_size_override ? 2 : 4);
        fused.to_reg = true;
    } else if (alu) {
        fused.sz = (fused.op & 1) ? (rex_w ? 8 : (operand_size_override ? 2 : 4)) : 1;
        fused.to_reg = (fused.op & 2) != 0;
    } else switch (fused.op) {
        case 0x80: case 0x84: case 0xF6: fused.sz = 1; break;
        case 0x81: case 0x83: case 0x85: case 0xF7: fused.sz = rex_w ? 8 : (operand_size_override ? 2 : 4); break;
        default: return false;
    }
    const u8 modrm = *ip++;
    const u8 mod = modrm >> 6, reg = (modrm >> 3) & 7, rm = modrm & 7;
    if (mod == 3) return false;
    fused.sub = alu ? static_cast<u8>(fused.op >> 3) : reg;
    if (rm == 4) {
        const u8 sib = *ip++;
        if (mod == 0 && (sib & 7) == 5) ip += 4;
    } else if (mod == 0 && rm == 5) ip += 4;
    if (mod == 1) ip += 1;
    else if (mod == 2) ip += 4;
    const auto imm8 = [&] {
        fused.imm = static_cast<u64>(static_cast<i64>(static_cast<i8>(*ip)));
        ip += 1;
    };
    const auto imm_v = [&] {
        if (operand_size_override) {
            i16 value;
            memcpy(&value, ip, 2);
            ip += 2;
            fused.imm = static_cast<u64>(static_cast<i64>(value));
        } else {
            i32 value;
            memcpy(&value, ip, 4);
            ip += 4;
            fused.imm = static_cast<u64>(static_cast<i64>(value));
        }
    };
    switch (fused.op) {
        case 0x80: case 0x83: imm8(); break;
        case 0x81: imm_v(); break;
        case 0xF6: if (reg <= 1) imm8(); else if (reg >= 4) return false; break; // MUL/DIV r/m8
        case 0xF7: if (reg <= 1) imm_v(); else if (reg >= 4) return false; break;
        default: // test r/m, r, the ALU ops, imul: the register operand
            fused.src = reg | ((rex & 4) ? 8u : 0u);
            fused.high_byte = fused.sz == 1 && !rex && reg >= 4;
            if (fused.high_byte) fused.src = reg - 4;
            break;
    }
    fused.len = static_cast<u32>(ip - insn_start);
    return true;
}

inline void run_fused(const fused_access &fused, u64 memory, u64 src, u64 flags, u64 &result_out, bool &writes, u64 &flags_out) {
    const u32 bits = fused.sz * 8u;
    const u64 mask = bits == 64 ? ~0ull : (1ull << bits) - 1, sign = 1ull << (bits - 1);
    const bool cf_in = flags & 1u;
    memory &= mask;
    u64 operand = fused.imm & mask;
    const bool imm_form = (fused.op >= 0x80 && fused.op <= 0x83) || fused.op == 0xF6 || fused.op == 0xF7;
    if (!imm_form) operand = (fused.high_byte ? src >> 8 : src) & mask;
    u64 result = 0;
    bool cf = false, of = false, af = false, logic = false, flags_change = true;
    const auto add = [&](u64 x, u64 y, u64 carry) {
        result = (x + y + carry) & mask;
        cf = bits == 64 ? (result < x || (carry && result == x)) : (x + y + carry) > mask;
        of = ((x ^ result) & (y ^ result) & sign) != 0;
        af = ((x ^ y ^ result) & 0x10) != 0;
    };
    const auto sub = [&](u64 x, u64 y, u64 carry) {
        result = (x - y - carry) & mask;
        cf = x < y || (carry && x == y);
        of = ((x ^ y) & (x ^ result) & sign) != 0;
        af = ((x ^ y ^ result) & 0x10) != 0;
    };
    writes = false;
    if (fused.op == 0x84 || fused.op == 0x85) {
        result = memory & operand;
        logic = true;
    } else if (fused.op == 0xF6 || fused.op == 0xF7) {
        switch (fused.sub) {
            case 0: case 1: result = memory & operand; logic = true; break; // TEST r/m, imm
            case 2: result = ~memory & mask; writes = true; flags_change = false; break; // NOT: no flags
            default: sub(0, memory, 0); cf = memory != 0; writes = true; break; // NEG
        }
    } else if (fused.op == 0xAF) {
        // IMUL r, r/m: the register times memory; CF = OF = the signed product does not fit (SF/ZF/PF/AF undefined)
        const auto sign_extend = [&](u64 value) { return bits == 64 ? static_cast<i64>(value) : static_cast<i64>(value << (64 - bits)) >> (64 - bits); };
        const __int128 product = static_cast<__int128>(sign_extend(operand)) * sign_extend(memory);
        result = static_cast<u64>(product) & mask;
        cf = of = static_cast<__int128>(sign_extend(result)) != product;
        writes = true;
    } else {
        // group 1 and the ALU ops: memory OP operand, or the register OP memory
        const u64 x = fused.to_reg ? operand : memory, y = fused.to_reg ? memory : operand;
        writes = fused.sub != 7;
        switch (fused.sub) {
            case 0: add(x, y, 0); break; // ADD
            case 1: result = x | y; logic = true; break; // OR
            case 2: add(x, y, cf_in); break; // ADC
            case 3: sub(x, y, cf_in); break; // SBB
            case 4: result = x & y; logic = true; break; // AND
            case 5: case 7: sub(x, y, 0); break; // SUB, CMP
            default: result = x ^ y; logic = true; break; // XOR
        }
    }
    result_out = result;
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
    if (!__builtin_parity(static_cast<u32>(result & 0xFF))) flags_out |= PF;
    if (af) flags_out |= AF;
    if (!result) flags_out |= ZF;
    if (result & sign) flags_out |= SF;
    if (of) flags_out |= OF;
}

// a 32-bit result zeroes the upper half, an 8- or 16-bit one keeps the rest.
inline u64 fused_reg_result(const fused_access &fused, u64 old, u64 result) {
    switch (fused.sz) {
        case 1: return fused.high_byte ? (old & ~0xFF00ull) | ((result & 0xFF) << 8) : (old & ~0xFFull) | (result & 0xFF);
        case 2: return (old & ~0xFFFFull) | (result & 0xFFFF);
        case 4: return result & 0xFFFF'FFFFull;
        default: return result;
    }
}

} // namespace dc_fastmem
