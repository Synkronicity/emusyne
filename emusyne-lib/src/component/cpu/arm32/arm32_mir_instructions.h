#pragma once

#include "arm32_mir.h"

namespace ARM32 {

// Reg-shift reads the shift amount's low byte at runtime: only then does shift==0 leave C
// untouched, and shifts >= 32 have defined results.
template<armtype cpukind>
bool arm32_mir<cpukind>::emit_operand2(emit_state &S, u32 opc, bool wanted_carry, MIR_reg_t val) {
    const bool reg_form = !(opc & (1u << 25));
    if (!reg_form) { // 8-bit immediate rotated right by 2*rot
        u32 imm = opc & 0xFF, rot = ((opc >> 8) & 0xF) * 2;
        u32 v = rot ? ((imm >> rot) | (imm << (32 - rot))) : imm;
        e2(S, MIR_MOV, R(val), I(v));
        if (wanted_carry && rot) { need_flags(S); e2(S, MIR_MOV, R(S.rc), I(v >> 31)); } // rot==0: C unchanged
        return true;
    }
    const u32 rm = opc & 0xF, type = (opc >> 5) & 3;
    const bool by_reg = (opc >> 4) & 1;
    // PC reads as current instruction + 8, +12 when shift-by-register.
    if (rm == 15) e2(S, MIR_MOV, R(val), I(S.pc + (by_reg ? 12 : 8)));
    else e2(S, MIR_MOV, R(val), guest_reg(S, rm));

    if (!by_reg) {
        u32 amt = (opc >> 7) & 0x1F;
        if (wanted_carry) need_flags(S);
        switch (type) {
            case 0: // LSL #amt; amt==0: identity, C unchanged
                if (amt) { if (wanted_carry) { e3(S, MIR_URSH, R(S.rc), R(val), I(32 - amt)); e3(S, MIR_AND, R(S.rc), R(S.rc), I(1)); }
                           e3(S, MIR_LSH, R(val), R(val), I(amt)); e3(S, MIR_AND, R(val), R(val), I(0xFFFF'FFFF)); }
                break;
            case 1: // LSR: #0 encodes #32, result 0, C = bit31
                if (wanted_carry) { e3(S, MIR_URSH, R(S.rc), R(val), I(amt ? amt - 1 : 31)); e3(S, MIR_AND, R(S.rc), R(S.rc), I(1)); }
                if (amt) { e3(S, MIR_AND, R(val), R(val), I(0xFFFF'FFFF)); e3(S, MIR_URSH, R(val), R(val), I(amt)); }
                else e2(S, MIR_MOV, R(val), I(0));
                break;
            case 2: // ASR: #0 encodes #32, result/C = sign fill
                e2(S, MIR_EXT32, R(val), R(val));
                if (wanted_carry) { e3(S, MIR_RSH, R(S.rc), R(val), I(amt ? amt - 1 : 31)); e3(S, MIR_AND, R(S.rc), R(S.rc), I(1)); }
                e3(S, MIR_RSH, R(val), R(val), I(amt ? amt : 31));
                if (!amt) e3(S, MIR_RSH, R(val), R(val), I(1));
                e3(S, MIR_AND, R(val), R(val), I(0xFFFF'FFFF));
                break;
            case 3: // ROR #amt; #0 encodes RRX: C into bit31, C out = old bit0
                if (amt) {
                    if (wanted_carry) { e3(S, MIR_URSH, R(S.rc), R(val), I(amt - 1)); e3(S, MIR_AND, R(S.rc), R(S.rc), I(1)); }
                    e3(S, MIR_LSH, R(S.t0), R(val), I(32 - amt));
                    e3(S, MIR_AND, R(val), R(val), I(0xFFFF'FFFF)); e3(S, MIR_URSH, R(val), R(val), I(amt));
                    e3(S, MIR_OR, R(val), R(val), R(S.t0)); e3(S, MIR_AND, R(val), R(val), I(0xFFFF'FFFF));
                } else { // RRX always reads C
                    need_flags(S);
                    e3(S, MIR_AND, R(S.t0), R(val), I(1));
                    e3(S, MIR_AND, R(val), R(val), I(0xFFFF'FFFF)); e3(S, MIR_URSH, R(val), R(val), I(1));
                    e3(S, MIR_LSH, R(S.t1), R(S.rc), I(31));
                    e3(S, MIR_OR, R(val), R(val), R(S.t1));
                    if (wanted_carry) e2(S, MIR_MOV, R(S.rc), R(S.t0));
                }
                break;
        }
        return true;
    }
    // Shift-by-register: amount = Rs & 0xFF at runtime; amt==0 keeps value and C.
    const u32 rs = (opc >> 8) & 0xF;
    MIR_reg_t amt = MIR_new_func_reg(ctx, S.fn, MIR_T_I64, uniq(S, "sa").c_str());
    if (rs == 15) e2(S, MIR_MOV, R(amt), I((S.pc + 8) & 0xFF));
    else { e2(S, MIR_MOV, R(amt), guest_reg(S, rs)); e3(S, MIR_AND, R(amt), R(amt), I(0xFF)); }
    emit_charge(S, L.idle_charge);
    if (wanted_carry) need_flags(S);
    MIR_label_t done = MIR_new_label(ctx);
    AP(S, MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, done), R(amt), I(0)));
    switch (type) {
        case 0: { // LSL: C = amt>32 ? 0 : bit(32-amt); res = amt>31 ? 0 : v<<amt
            if (wanted_carry) {
                MIR_label_t c0 = MIR_new_label(ctx), cd = MIR_new_label(ctx);
                AP(S, MIR_new_insn(ctx, MIR_UBGT, MIR_new_label_op(ctx, c0), R(amt), I(32)));
                e2(S, MIR_MOV, R(S.t0), I(32)); e3(S, MIR_SUB, R(S.t0), R(S.t0), R(amt));
                e3(S, MIR_URSH, R(S.rc), R(val), R(S.t0)); e3(S, MIR_AND, R(S.rc), R(S.rc), I(1));
                AP(S, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, cd)));
                AP(S, c0); e2(S, MIR_MOV, R(S.rc), I(0)); AP(S, cd);
            }
            MIR_label_t z = MIR_new_label(ctx);
            AP(S, MIR_new_insn(ctx, MIR_UBGT, MIR_new_label_op(ctx, z), R(amt), I(31)));
            e3(S, MIR_LSH, R(val), R(val), R(amt));
            e3(S, MIR_AND, R(val), R(val), I(0xFFFF'FFFF));
            AP(S, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, done)));
            AP(S, z); e2(S, MIR_MOV, R(val), I(0));
            break;
        }
        case 1: { // LSR: C = amt>32 ? 0 : bit(amt-1); res = amt>31 ? 0 : v>>amt
            if (wanted_carry) {
                MIR_label_t c0 = MIR_new_label(ctx), cd = MIR_new_label(ctx);
                AP(S, MIR_new_insn(ctx, MIR_UBGT, MIR_new_label_op(ctx, c0), R(amt), I(32)));
                e3(S, MIR_SUB, R(S.t0), R(amt), I(1));
                e3(S, MIR_URSH, R(S.rc), R(val), R(S.t0)); e3(S, MIR_AND, R(S.rc), R(S.rc), I(1));
                AP(S, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, cd)));
                AP(S, c0); e2(S, MIR_MOV, R(S.rc), I(0)); AP(S, cd);
            }
            MIR_label_t z = MIR_new_label(ctx);
            AP(S, MIR_new_insn(ctx, MIR_UBGT, MIR_new_label_op(ctx, z), R(amt), I(31)));
            e3(S, MIR_AND, R(val), R(val), I(0xFFFF'FFFF));
            e3(S, MIR_URSH, R(val), R(val), R(amt));
            AP(S, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, done)));
            AP(S, z); e2(S, MIR_MOV, R(val), I(0));
            break;
        }
        case 2: { // ASR: amt>=32: res = sign-fill, C = bit31; else res = sval>>amt, C = bit(amt-1)
            MIR_reg_t sv = MIR_new_func_reg(ctx, S.fn, MIR_T_I64, uniq(S, "sv").c_str());
            e2(S, MIR_EXT32, R(sv), R(val));
            if (wanted_carry) {
                MIR_label_t c31 = MIR_new_label(ctx), cd = MIR_new_label(ctx);
                AP(S, MIR_new_insn(ctx, MIR_UBGE, MIR_new_label_op(ctx, c31), R(amt), I(32)));
                e3(S, MIR_SUB, R(S.t0), R(amt), I(1));
                e3(S, MIR_URSH, R(S.rc), R(val), R(S.t0)); e3(S, MIR_AND, R(S.rc), R(S.rc), I(1));
                AP(S, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, cd)));
                AP(S, c31); e3(S, MIR_URSH, R(S.rc), R(val), I(31)); e3(S, MIR_AND, R(S.rc), R(S.rc), I(1)); AP(S, cd);
            }
            MIR_label_t s31 = MIR_new_label(ctx), sm = MIR_new_label(ctx);
            AP(S, MIR_new_insn(ctx, MIR_UBGT, MIR_new_label_op(ctx, s31), R(amt), I(31)));
            e3(S, MIR_RSH, R(val), R(sv), R(amt));
            AP(S, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, sm)));
            AP(S, s31); e3(S, MIR_RSH, R(val), R(sv), I(31));
            AP(S, sm); e3(S, MIR_AND, R(val), R(val), I(0xFFFF'FFFF));
            break;
        }
        case 3: { // ROR: r = amt&31; r!=0 rotates; C = bit31 of the result either way
            MIR_reg_t r5 = MIR_new_func_reg(ctx, S.fn, MIR_T_I64, uniq(S, "sr").c_str());
            e3(S, MIR_AND, R(r5), R(amt), I(31));
            MIR_label_t norot = MIR_new_label(ctx);
            AP(S, MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, norot), R(r5), I(0)));
            e2(S, MIR_MOV, R(S.t0), I(32)); e3(S, MIR_SUB, R(S.t0), R(S.t0), R(r5));
            e3(S, MIR_LSH, R(S.t1), R(val), R(S.t0));
            e3(S, MIR_AND, R(val), R(val), I(0xFFFF'FFFF));
            e3(S, MIR_URSH, R(val), R(val), R(r5));
            e3(S, MIR_OR, R(val), R(val), R(S.t1));
            e3(S, MIR_AND, R(val), R(val), I(0xFFFF'FFFF));
            AP(S, norot);
            if (wanted_carry) { e3(S, MIR_URSH, R(S.rc), R(val), I(31)); e3(S, MIR_AND, R(S.rc), R(S.rc), I(1)); }
            break;
        }
    }
    AP(S, done);
    return true;
}

template<armtype cpukind>
bool arm32_mir<cpukind>::emit_mrs(emit_state &S, u32 opc) {
    if (opc & (1u << 22)) return false; // SPSR
    const u32 rd = (opc >> 12) & 0xF;
    if (rd == 15) return false;
    MIR_reg_t v = MIR_new_func_reg(ctx, S.fn, MIR_T_I64, uniq(S, "ps").c_str());
    compose_cpsr(S, v);
    set_guest(S, rd, R(v));
    return true;
}

// MSR CPSR, Rm/#imm: the f/s/x/c field bits pick the byte mask, user mode narrows it to the
// flags byte, and writing the control byte forces mode bit 4. ARM7 charges no idle for MSR.
template<armtype cpukind>
bool arm32_mir<cpukind>::emit_msr(emit_state &S, u32 opc, bool imm_form) {
    if (opc & (1u << 22)) return false; // SPSR form
    u32 mask_base = 0;
    if (opc & (1u << 19)) mask_base |= 0xFF00'0000;
    if (opc & (1u << 18)) mask_base |= 0x00FF'0000;
    if (opc & (1u << 17)) mask_base |= 0x0000'FF00;
    if (opc & (1u << 16)) mask_base |= 0x0000'00FF;
    // v5+ charges idle(2) when s/x/c are set
    if constexpr (cpukind > AT_ARM7TDMI) { if (mask_base & 0x00FF'FFFF) return false; }
    MIR_reg_t val = MIR_new_func_reg(ctx, S.fn, MIR_T_I64, uniq(S, "mv").c_str());
    if (imm_form) {
        u32 is = ((opc >> 8) & 0xF) << 1, im = opc & 0xFF;
        if (is) im = (im << (32 - is)) | (im >> is);
        e2(S, MIR_MOV, R(val), I(im));
    } else {
        const u32 rm = opc & 0xF;
        if (rm == 15) return false;
        e2(S, MIR_MOV, R(val), guest_reg(S, rm));
    }
    need_flags(S);
    MIR_reg_t cur = MIR_new_func_reg(ctx, S.fn, MIR_T_I64, uniq(S, "mc").c_str());
    MIR_reg_t msk = MIR_new_func_reg(ctx, S.fn, MIR_T_I64, uniq(S, "mm").c_str());
    MIR_reg_t nv = MIR_new_func_reg(ctx, S.fn, MIR_T_I64, uniq(S, "mn").c_str());
    MIR_reg_t tm = MIR_new_func_reg(ctx, S.fn, MIR_T_I64, uniq(S, "mt").c_str());
    compose_cpsr(S, cur);
    e2(S, MIR_MOV, R(msk), I(mask_base));
    if (mask_base & 0x00FF'FFFF) { // user mode sees only the flags byte
        MIR_label_t nu = MIR_new_label(ctx);
        e3(S, MIR_AND, R(tm), R(cur), I(0x1F));
        AP(S, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, nu), R(tm), I(ARM32::M_user)));
        e2(S, MIR_MOV, R(msk), I(mask_base & 0xFF00'0000));
        AP(S, nu);
    }
    if (mask_base & 0xFF) { // control byte written: force mode bit 4
        MIR_label_t nf = MIR_new_label(ctx);
        e3(S, MIR_AND, R(tm), R(msk), I(0xFF));
        AP(S, MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, nf), R(tm), I(0)));
        e3(S, MIR_OR, R(val), R(val), I(0x10));
        AP(S, nf);
    }
    e3(S, MIR_XOR, R(nv), R(msk), I(0xFFFF'FFFF));
    e3(S, MIR_AND, R(nv), R(nv), R(cur));
    e3(S, MIR_AND, R(tm), R(val), R(msk));
    e3(S, MIR_OR, R(nv), R(nv), R(tm));
    e3(S, MIR_AND, R(nv), R(nv), I(0xFFFF'FFFF));
    e2(S, MIR_MOV, MB(MIR_T_U32, L.cpsr_rel, S.hotr), R(nv));
    e3(S, MIR_URSH, R(S.rn), R(nv), I(31));
    e3(S, MIR_URSH, R(S.rz), R(nv), I(30)); e3(S, MIR_AND, R(S.rz), R(S.rz), I(1));
    e3(S, MIR_URSH, R(S.rc), R(nv), I(29)); e3(S, MIR_AND, R(S.rc), R(S.rc), I(1));
    e3(S, MIR_URSH, R(S.rv), R(nv), I(28)); e3(S, MIR_AND, R(S.rv), R(S.rv), I(1));
    if (!(mask_base & 0xFF)) return true; // flags-only: no mode move, no I/F change
    MIR_reg_t um = MIR_new_func_reg(ctx, S.fn, MIR_T_I64, uniq(S, "mu").c_str());
    e3(S, MIR_XOR, R(um), R(nv), I(0xFFFF'FFFF));
    e3(S, MIR_AND, R(um), R(um), R(cur));
    e3(S, MIR_AND, R(um), R(um), I(0xC0)); // I or F cleared: newly unmasked
    e3(S, MIR_XOR, R(tm), R(cur), R(nv));
    e3(S, MIR_AND, R(tm), R(tm), I(0x1F)); // mode moved
    e3(S, MIR_OR, R(um), R(um), R(tm));
    flush_charge(S); flush_icount(S);
    MIR_label_t stay = MIR_new_label(ctx);
    AP(S, MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, stay), R(um), I(0)));
    MIR_label_t lab = MIR_new_label(ctx);
    AP(S, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, lab)));
    S.dexits.push_back({lab, 0, false, S.pc, true});
    AP(S, stay);
    return true;
}

template<armtype cpukind>
bool arm32_mir<cpukind>::emit_data_proc(emit_state &S, u32 opc) {
    const u32 op = (opc >> 21) & 0xF, rn = (opc >> 16) & 0xF, rd = (opc >> 12) & 0xF;
    const bool setf = (opc >> 20) & 1;
    const bool is_test = op >= 8 && op <= 11; // TST/TEQ/CMP/CMN: no Rd
    const bool logical = (op <= 1) || (op >= 8 && op <= 9) || op >= 12; // C from shifter
    if (rd == 15 && setf) return false; // SPSR restore
    if (rd == 15 && is_test) return false; // unpredictable form
    if (setf) need_flags(S);

    MIR_reg_t op2 = MIR_new_func_reg(ctx, S.fn, MIR_T_I64, uniq(S, "o2").c_str());
    // logical+S wants the shifter carry-out; arithmetic C comes from the ALU instead
    if (!emit_operand2(S, opc, setf && logical, op2)) return false;

    MIR_reg_t a = MIR_new_func_reg(ctx, S.fn, MIR_T_I64, uniq(S, "a").c_str());
    const bool needs_rn = !(op == 13 || op == 15); // MOV/MVN have no Rn
    const bool by_reg_shift = !(opc & (1u << 25)) && (opc & (1u << 4));
    if (needs_rn) {
        // reg-shift form: R15 reads as pc+12
        if (rn == 15) e2(S, MIR_MOV, R(a), I(S.pc + (by_reg_shift ? 12 : 8)));
        else e2(S, MIR_MOV, R(a), guest_reg(S, rn));
    }
    MIR_reg_t r = MIR_new_func_reg(ctx, S.fn, MIR_T_I64, uniq(S, "r").c_str());
    auto arith_flags = [&](bool sub, bool rsb, MIR_reg_t x, MIR_reg_t y) {
        if (!setf) return;
        // Subtraction is a + ~b + 1, +C for SBC, where bit32 encodes ARM's not-borrow convention.
        e3(S, MIR_URSH, R(S.rc), R(r), I(32));
        e3(S, MIR_AND, R(S.rc), R(S.rc), I(1));
        // V: sign(x)==sign(y') && sign(res)!=sign(x), y' = y or ~y for sub
        e3(S, MIR_XOR, R(S.t0), R(x), R(y));
        e3(S, MIR_XOR, R(S.t1), R(x), R(r));
        if (sub || rsb) { e3(S, MIR_AND, R(S.t0), R(S.t0), R(S.t1)); }
        else { e3(S, MIR_XOR, R(S.t0), R(S.t0), I(0x8000'0000)); e3(S, MIR_AND, R(S.t0), R(S.t0), R(S.t1)); }
        e3(S, MIR_URSH, R(S.rv), R(S.t0), I(31));
        e3(S, MIR_AND, R(S.rv), R(S.rv), I(1));
    };
    auto z32 = [&](MIR_reg_t x) { e3(S, MIR_AND, R(x), R(x), I(0xFFFF'FFFF)); };
    switch (op) {
        case 0: case 8: e3(S, MIR_AND, R(r), R(a), R(op2)); break; // AND/TST
        case 1: case 9: e3(S, MIR_XOR, R(r), R(a), R(op2)); break; // EOR/TEQ
        case 2: case 10: z32(a); z32(op2); // SUB/CMP: a + ~b + 1
                         e3(S, MIR_XOR, R(S.t2), R(op2), I(0xFFFF'FFFF));
                         e3(S, MIR_ADD, R(r), R(a), R(S.t2)); e3(S, MIR_ADD, R(r), R(r), I(1));
                         arith_flags(true, false, a, op2); break;
        case 3:          z32(a); z32(op2); // RSB: b + ~a + 1
                         e3(S, MIR_XOR, R(S.t2), R(a), I(0xFFFF'FFFF));
                         e3(S, MIR_ADD, R(r), R(op2), R(S.t2)); e3(S, MIR_ADD, R(r), R(r), I(1));
                         arith_flags(false, true, op2, a); break;
        case 4: case 11: z32(a); z32(op2); // ADD/CMN
                         e3(S, MIR_ADD, R(r), R(a), R(op2));
                         arith_flags(false, false, a, op2); break;
        case 5:          need_flags(S); z32(a); z32(op2); // ADC
                         e3(S, MIR_ADD, R(r), R(a), R(op2)); e3(S, MIR_ADD, R(r), R(r), R(S.rc));
                         arith_flags(false, false, a, op2); break;
        case 6:          need_flags(S); z32(a); z32(op2); // SBC: a + ~b + C
                         e3(S, MIR_XOR, R(S.t2), R(op2), I(0xFFFF'FFFF));
                         e3(S, MIR_ADD, R(r), R(a), R(S.t2)); e3(S, MIR_ADD, R(r), R(r), R(S.rc));
                         arith_flags(true, false, a, op2); break;
        case 7:          need_flags(S); z32(a); z32(op2); // RSC: b + ~a + C
                         e3(S, MIR_XOR, R(S.t2), R(a), I(0xFFFF'FFFF));
                         e3(S, MIR_ADD, R(r), R(op2), R(S.t2)); e3(S, MIR_ADD, R(r), R(r), R(S.rc));
                         arith_flags(false, true, op2, a); break;
        case 12: e3(S, MIR_OR, R(r), R(a), R(op2)); break; // ORR
        case 13: e2(S, MIR_MOV, R(r), R(op2)); break; // MOV
        case 14:         e3(S, MIR_XOR, R(S.t2), R(op2), I(0xFFFF'FFFF)); // BIC
                         e3(S, MIR_AND, R(r), R(a), R(S.t2)); break;
        case 15:         e3(S, MIR_XOR, R(r), R(op2), I(0xFFFF'FFFF)); // MVN
                         e3(S, MIR_AND, R(r), R(r), I(0xFFFF'FFFF)); break;
    }
    if (setf) { // N/Z from the truncated result
        e3(S, MIR_AND, R(S.t2), R(r), I(0xFFFF'FFFF));
        e3(S, MIR_URSH, R(S.rn), R(S.t2), I(31));
        MIR_reg_t z = S.t0;
        e3(S, MIR_EQ, R(z), R(S.t2), I(0));
        e2(S, MIR_MOV, R(S.rz), R(z));
    }
    if (!is_test) {
        if (rd == 15) { // branch via ALU result: PC = result, pipeline refill
            S.pending_charge += 2.0 * L.fetch_charge; // 2 refill fetches
            e3(S, MIR_AND, R(r), R(r), I(0xFFFF'FFFC));
            e3(S, MIR_ADD, R(r), R(r), I(8));
            set_guest(S, 15, R(r));
            return true;
        }
        set_guest(S, rd, R(r));
    }
    return true;
}

template<armtype cpukind>
bool arm32_mir<cpukind>::emit_b_bl(emit_state &S, u32 opc, u32 block_start) {
    i32 off = static_cast<i32>(opc << 8) >> 6; // 24-bit signed word offset -> bytes
    u32 target = S.pc + 8 + static_cast<u32>(off);
    if ((opc >> 24) & 1) set_guest(S, 14, I(S.pc + 4)); // BL: LR = next ins
    S.pending_charge += 2.0 * L.fetch_charge; // pipeline refill: 2 fetches
    flush_charge(S); flush_icount(S);
    if (target == block_start) {
        MIR_reg_t nei = MIR_new_func_reg(ctx, S.fn, MIR_T_I64, uniq(S, "nei").c_str());
        e2(S, MIR_MOV, R(nei), MB(MIR_T_I64, 0, S.nevaddr));
        e3(S, MIR_MUL, R(nei), R(nei), R(S.tsc));
        AP(S, MIR_new_insn(ctx, MIR_BLT, MIR_new_label_op(ctx, S.head), R(S.clkr), R(nei)));
    }
    set_pc_exit(S, target + 8);
    MIR_label_t lab = MIR_new_label(ctx);
    AP(S, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, lab)));
    S.dexits.push_back({lab, target, true, 0, false});
    return true;
}

template<armtype cpukind>
bool arm32_mir<cpukind>::emit_ldr_str(emit_state &S, u32 opc) {
    const bool imm_form = !(opc & (1u << 25));
    const bool pre = (opc >> 24) & 1, up = (opc >> 23) & 1, byte = (opc >> 22) & 1;
    const bool wb = (opc >> 21) & 1, load = (opc >> 20) & 1;
    const u32 rn = (opc >> 16) & 0xF, rd = (opc >> 12) & 0xF;
    if (!pre && wb) return false; // post-indexed T-form, user-mode access
    if (rd == 15) return false;
    if (rn == 15 && wb) return false;

    MIR_reg_t off = MIR_new_func_reg(ctx, S.fn, MIR_T_I64, uniq(S, "of").c_str());
    if (imm_form) e2(S, MIR_MOV, R(off), I(opc & 0xFFF));
    else {
        if (opc & (1u << 4)) return false; // reg-shift-by-reg offset: cannot encode
        if (!emit_operand2(S, opc & ~(1u << 25), false, off)) return false; // constant-shift reg offset
    }
    MIR_reg_t addr = MIR_new_func_reg(ctx, S.fn, MIR_T_I64, uniq(S, "ad").c_str());
    if (rn == 15) e2(S, MIR_MOV, R(addr), I(S.pc + 8));
    else e2(S, MIR_MOV, R(addr), guest_reg(S, rn));
    MIR_reg_t ea = MIR_new_func_reg(ctx, S.fn, MIR_T_I64, uniq(S, "ea").c_str());
    if (up) e3(S, MIR_ADD, R(ea), R(addr), R(off));
    else e3(S, MIR_SUB, R(ea), R(addr), R(off));
    MIR_reg_t use = pre ? ea : addr; // pre-index: use ea; post-index: use base, then wb ea
    if (wb || !pre) { e3(S, MIR_AND, R(ea), R(ea), I(0xFFFF'FFFF)); set_guest(S, rn, R(ea)); }

    flush_charge(S);
    e3(S, MIR_AND, R(use), R(use), I(L.addr_mask));
#if ARM32_LOCKSTEP
    if (load && lockstep) {
        emit_slow_read(S, use, byte ? 1 : 4, S.t1);
        if (!byte) emit_ldr_rotate(S, use);
        emit_charge(S, L.idle_charge);
        set_guest(S, rd, R(S.t1));
        return true;
    }
#endif
    if (load) {
        MIR_label_t slow = MIR_new_label(ctx), done = MIR_new_label(ctx);
        AP(S, MIR_new_insn(ctx, MIR_UBGE, MIR_new_label_op(ctx, slow), R(use), I(static_cast<i64>(L.ram_bit))));
        { // word loads on ARM rotate unaligned data
            emit_charge(S, byte ? L.data_charge16 : L.data_charge32);
            e3(S, MIR_AND, R(S.t0), R(use), I(L.ram_mask));
            if (byte) e2(S, MIR_MOV, R(S.t1), MX(MIR_T_U8, 0, S.ramr, S.t0, 1));
            else {
                e3(S, MIR_AND, R(S.t2), R(S.t0), I(~3ll));
                e2(S, MIR_MOV, R(S.t1), MX(MIR_T_U32, 0, S.ramr, S.t2, 1));
                emit_ldr_rotate(S, S.t0);
            }
            AP(S, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, done)));
        }
        AP(S, slow);
        emit_slow_read(S, use, byte ? 1 : 4, S.t1);
        if (!byte) emit_ldr_rotate(S, use);
        AP(S, done);
        emit_charge(S, L.idle_charge);
        set_guest(S, rd, R(S.t1));
    } else {
        e2(S, MIR_MOV, R(S.t1), guest_reg(S, rd));
        if (byte) e3(S, MIR_AND, R(S.t1), R(S.t1), I(0xFF));
#if ARM32_LOCKSTEP
        if (!lockstep)
#endif
        {
            MIR_label_t slow = MIR_new_label(ctx), done = MIR_new_label(ctx);
            AP(S, MIR_new_insn(ctx, MIR_UBGE, MIR_new_label_op(ctx, slow), R(use), I(static_cast<i64>(L.ram_bit))));
            e3(S, MIR_AND, R(S.t0), R(use), I(L.ram_mask));
            emit_charge(S, byte ? L.data_charge16 : L.data_charge32);
            if (byte) e2(S, MIR_MOV, MX(MIR_T_U8, 0, S.ramr, S.t0, 1), R(S.t1));
            else { // word stores go to the aligned address
                e3(S, MIR_AND, R(S.t2), R(S.t0), I(~3ll));
                e2(S, MIR_MOV, MX(MIR_T_U32, 0, S.ramr, S.t2, 1), R(S.t1));
            }
            AP(S, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, done)));
            AP(S, slow);
            emit_slow_write(S, use, S.t1, byte ? 1 : 4);
            AP(S, done);
        }
#if ARM32_LOCKSTEP
        else {
            emit_slow_write(S, use, S.t1, byte ? 1 : 4);
        }
#endif
    }
    return true;
}
template<armtype cpukind>
void arm32_mir<cpukind>::emit_ldr_rotate(emit_state &S, MIR_reg_t addr_reg) {
    e3(S, MIR_AND, R(S.t2), R(addr_reg), I(3));
    e3(S, MIR_LSH, R(S.t2), R(S.t2), I(3));
    e3(S, MIR_URSH, R(S.t3), R(S.t1), R(S.t2));
    e3(S, MIR_SUB, R(S.t2), I_op64(S), R(S.t2));
    e3(S, MIR_LSH, R(S.t1), R(S.t1), R(S.t2));
    e3(S, MIR_OR, R(S.t1), R(S.t1), R(S.t3));
    e3(S, MIR_AND, R(S.t1), R(S.t1), I(0xFFFF'FFFF));
}

// Base writeback lands after the FIRST transfer, which also reproduces the base-in-list store
// semantics. Word transfers are aligned; no LDR-style rotate in LDM.
template<armtype cpukind>
bool arm32_mir<cpukind>::emit_ldm_stm(emit_state &S, u32 opc) {
    const bool pre_raw = (opc >> 24) & 1, up = (opc >> 23) & 1, sbit = (opc >> 22) & 1;
    const bool wb = (opc >> 21) & 1, load = (opc >> 20) & 1;
    const u32 rn = (opc >> 16) & 0xF, rlist = opc & 0xFFFF;
    if (sbit || rn == 15 || rlist == 0 || (rlist & 0x8000)) return false;
    u32 rcount = 0; for (u32 i = 0; i < 16; i++) rcount += (rlist >> i) & 1;
    const u32 byte_sz = rcount * 4;
    const bool pre = up ? pre_raw : !pre_raw; // descending walks ascending addresses from base-byte_sz

    MIR_reg_t cur = MIR_new_func_reg(ctx, S.fn, MIR_T_I64, uniq(S, "lc").c_str());
    MIR_reg_t base = MIR_new_func_reg(ctx, S.fn, MIR_T_I64, uniq(S, "lb").c_str());
    e2(S, MIR_MOV, R(cur), guest_reg(S, rn));
    if (!up) { e3(S, MIR_SUB, R(cur), R(cur), I(byte_sz)); e2(S, MIR_MOV, R(base), R(cur)); }
    else { e3(S, MIR_ADD, R(base), R(cur), I(byte_sz)); }
    e3(S, MIR_AND, R(base), R(base), I(0xFFFF'FFFF));

    flush_charge(S);
    u32 off = 0; bool first = true;
    for (u32 i = 0; i < 16; i++) {
        if (!((rlist >> i) & 1)) continue;
        if (pre) off += 4; // pre: increment-then-access; post: access-then-increment
        MIR_reg_t ea = S.a0;
        e3(S, MIR_ADD, R(ea), R(cur), I(off));
        e3(S, MIR_AND, R(ea), R(ea), I(L.addr_mask & ~3u));
        if (load) {
            emit_mem_word_load(S, ea, S.t1);
            if (wb && first) set_guest(S, rn, R(base));
            set_guest(S, i, R(S.t1));
        } else {
            e2(S, MIR_MOV, R(S.t1), guest_reg(S, i));
            emit_slow_write(S, ea, S.t1, 4);
            if (wb && first) set_guest(S, rn, R(base));
        }
        if (!pre) off += 4;
        first = false;
    }
    if (load) emit_charge(S, L.idle_charge);
    return true;
}

template<armtype cpukind>
void arm32_mir<cpukind>::emit_mem_word_load(emit_state &S, MIR_reg_t ea, MIR_reg_t out) {
#if ARM32_LOCKSTEP
    if (lockstep) { emit_slow_read(S, ea, 4, out); return; }
#endif
    MIR_label_t slow = MIR_new_label(ctx), done = MIR_new_label(ctx);
    AP(S, MIR_new_insn(ctx, MIR_UBGE, MIR_new_label_op(ctx, slow), R(ea), I(static_cast<i64>(L.ram_bit))));
    emit_charge(S, L.data_charge32);
    e3(S, MIR_AND, R(S.t0), R(ea), I(L.ram_mask & ~3u));
    e2(S, MIR_MOV, R(out), MX(MIR_T_U32, 0, S.ramr, S.t0, 1));
    AP(S, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, done)));
    AP(S, slow);
    emit_slow_read(S, ea, 4, out);
    AP(S, done);
}

// product = (acc ? Rn : 0) + Rm * Rs; NZ flags when S, C/V untouched. Booth cycles are
// data-dependent.
template<armtype cpukind>
bool arm32_mir<cpukind>::emit_mul_mla(emit_state &S, u32 opc) {
    const bool acc = (opc >> 21) & 1, setf = (opc >> 20) & 1;
    const u32 rd = (opc >> 16) & 0xF, rn = (opc >> 12) & 0xF, rs = (opc >> 8) & 0xF, rm = opc & 0xF;
    if (rd == 15 || rs == 15 || rm == 15 || rn == 15) return false;
    MIR_reg_t p = MIR_new_func_reg(ctx, S.fn, MIR_T_I64, uniq(S, "mp").c_str());
    e2(S, MIR_MOV, R(S.t0), guest_reg(S, rm));
    e2(S, MIR_MOV, R(S.t1), guest_reg(S, rs));
    flush_charge(S);
    {
        clk_sync_call(S);
        MIR_op_t args[6] = {MIR_new_ref_op(ctx, S.proto_w), MIR_new_ref_op(ctx, S.imp_mc),
                             R(S.cpu), R(S.t1), I(acc ? 1 : 0), I(0)};
        AP(S, MIR_new_insn_arr(ctx, MIR_CALL, 6, args));
        clk_reload(S);
    }
    e3(S, MIR_MUL, R(p), R(S.t0), R(S.t1));
    if (acc) { e2(S, MIR_MOV, R(S.t2), guest_reg(S, rn)); e3(S, MIR_ADD, R(p), R(p), R(S.t2)); }
    e3(S, MIR_AND, R(p), R(p), I(0xFFFF'FFFF));
    if (setf) {
        need_flags(S);
        e3(S, MIR_URSH, R(S.rn), R(p), I(31));
        e3(S, MIR_EQ, R(S.t0), R(p), I(0));
        e2(S, MIR_MOV, R(S.rz), R(S.t0));
    }
    set_guest(S, rd, R(p));
    return true;
}

} // namespace ARM32
