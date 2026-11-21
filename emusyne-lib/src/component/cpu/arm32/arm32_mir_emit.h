#pragma once

#include "arm32_mir.h"

namespace ARM32 {

template<armtype cpukind>
MIR_op_t arm32_mir<cpukind>::R(MIR_reg_t r) { return MIR_new_reg_op(ctx, r); }
template<armtype cpukind>
MIR_op_t arm32_mir<cpukind>::I(i64 v) { return MIR_new_int_op(ctx, v); }
template<armtype cpukind>
MIR_op_t arm32_mir<cpukind>::D(f64 v) { return MIR_new_double_op(ctx, v); }
template<armtype cpukind>
MIR_op_t arm32_mir<cpukind>::MB(MIR_type_t ty, i64 d, MIR_reg_t b) { return MIR_new_mem_op(ctx, ty, d, b, 0, 1); }
template<armtype cpukind>
MIR_op_t arm32_mir<cpukind>::MX(MIR_type_t ty, i64 d, MIR_reg_t b, MIR_reg_t x, u8 s) { return MIR_new_mem_op(ctx, ty, d, b, x, s); }
template<armtype cpukind>
void arm32_mir<cpukind>::AP(emit_state &S, MIR_insn_t i) { MIR_append_insn(ctx, S.fi, i); }
template<armtype cpukind>
void arm32_mir<cpukind>::e2(emit_state &S, MIR_insn_code_t c, MIR_op_t a, MIR_op_t b) { AP(S, MIR_new_insn(ctx, c, a, b)); }
template<armtype cpukind>
void arm32_mir<cpukind>::e3(emit_state &S, MIR_insn_code_t c, MIR_op_t a, MIR_op_t b, MIR_op_t d) { AP(S, MIR_new_insn(ctx, c, a, b, d)); }

template<armtype cpukind>
MIR_reg_t arm32_mir<cpukind>::gr_ref(emit_state &S, u32 i) {
    if (!S.gr[i]) {
        S.gr[i] = MIR_new_func_reg(ctx, S.fn, MIR_T_I64, uniq(S, "gr").c_str());
        MIR_insert_insn_before(ctx, S.fi, S.head, MIR_new_insn(ctx, MIR_MOV, R(S.gr[i]),
            MB(MIR_T_U32, static_cast<i64>(i) * 4, S.hotr)));
    }
    return S.gr[i];
}

template<armtype cpukind>
MIR_op_t arm32_mir<cpukind>::guest_reg(emit_state &S, u32 i) { return R(gr_ref(S, i)); }

template<armtype cpukind>
void arm32_mir<cpukind>::set_guest(emit_state &S, u32 i, MIR_op_t src) {
    MIR_reg_t r = gr_ref(S, i);
    S.gr_dirty[i] = true;
    e2(S, MIR_MOV, R(r), src);
    e3(S, MIR_AND, R(r), R(r), I(0xFFFF'FFFF));
}

template<armtype cpukind>
void arm32_mir<cpukind>::writeback_guest(emit_state &S) {
    for (u32 i = 0; i < 16; i++) if (S.gr_dirty[i])
        e2(S, MIR_MOV, MB(MIR_T_U32, static_cast<i64>(i) * 4, S.hotr), R(S.gr[i]));
}

// LDR's I-cycle: only when a CONDITIONAL instruction actually executes.
template<armtype cpukind>
MIR_op_t arm32_mir<cpukind>::charge_const(emit_state &S, i64 v) {
    auto it = S.charge_consts.find(v);
    if (it != S.charge_consts.end()) return R(it->second);
    MIR_reg_t r = MIR_new_func_reg(ctx, S.fn, MIR_T_I64, uniq(S, "cc").c_str());
    MIR_insert_insn_before(ctx, S.fi, S.head, MIR_new_insn(ctx, MIR_MOV, R(r), I(v)));
    S.charge_consts.emplace(v, r);
    return R(r);
}

template<armtype cpukind>
void arm32_mir<cpukind>::emit_charge(emit_state &S, i64 amt) {
    e3(S, MIR_ADD, R(S.clkr), R(S.clkr), charge_const(S, amt));
}

template<armtype cpukind>
void arm32_mir<cpukind>::flush_charge(emit_state &S) {
    if (S.pending_charge == 0) return;
    e3(S, MIR_ADD, R(S.clkr), R(S.clkr), charge_const(S, S.pending_charge));
    S.pending_charge = 0;
}

template<armtype cpukind>
void arm32_mir<cpukind>::need_flags(emit_state &S) {
    if (S.flags_live) return;
    S.flags_live = true;
    auto BH = [&](MIR_insn_t i) { MIR_insert_insn_before(ctx, S.fi, S.head, i); };
    BH(MIR_new_insn(ctx, MIR_MOV, R(S.rn), MB(MIR_T_U32, L.nzcv_rel + 0, S.hotr)));
    BH(MIR_new_insn(ctx, MIR_MOV, R(S.rz), MB(MIR_T_U32, L.nzcv_rel + 4, S.hotr)));
    BH(MIR_new_insn(ctx, MIR_MOV, R(S.rc), MB(MIR_T_U32, L.nzcv_rel + 8, S.hotr)));
    BH(MIR_new_insn(ctx, MIR_MOV, R(S.rv), MB(MIR_T_U32, L.nzcv_rel + 12, S.hotr)));
}

template<armtype cpukind>
void arm32_mir<cpukind>::compose_cpsr(emit_state &S, MIR_reg_t dst) {
    need_flags(S);
    e2(S, MIR_MOV, R(dst), MB(MIR_T_U32, L.cpsr_rel, S.hotr));
    e3(S, MIR_AND, R(dst), R(dst), I(0x0FFF'FFFF));
    e3(S, MIR_LSH, R(S.t0), R(S.rn), I(31)); e3(S, MIR_OR, R(dst), R(dst), R(S.t0));
    e3(S, MIR_LSH, R(S.t0), R(S.rz), I(30)); e3(S, MIR_OR, R(dst), R(dst), R(S.t0));
    e3(S, MIR_LSH, R(S.t0), R(S.rc), I(29)); e3(S, MIR_OR, R(dst), R(dst), R(S.t0));
    e3(S, MIR_LSH, R(S.t0), R(S.rv), I(28)); e3(S, MIR_OR, R(dst), R(dst), R(S.t0));
}

template<armtype cpukind>
void arm32_mir<cpukind>::writeback_flags(emit_state &S) {
    if (!S.flags_live) return;
    e2(S, MIR_MOV, MB(MIR_T_U32, L.nzcv_rel + 0, S.hotr), R(S.rn));
    e2(S, MIR_MOV, MB(MIR_T_U32, L.nzcv_rel + 4, S.hotr), R(S.rz));
    e2(S, MIR_MOV, MB(MIR_T_U32, L.nzcv_rel + 8, S.hotr), R(S.rc));
    e2(S, MIR_MOV, MB(MIR_T_U32, L.nzcv_rel + 12, S.hotr), R(S.rv));
}

template<armtype cpukind>
void arm32_mir<cpukind>::block_exit(emit_state &S) {
    flush_charge(S);
    clk_sync_call(S);
    writeback_flags(S);
    writeback_guest(S);
    e2(S, MIR_MOV, R(S.rr), I(0));
    AP(S, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, S.ret_lab)));
}

template<armtype cpukind>
void arm32_mir<cpukind>::emit_link_ret(emit_state &S, u32 target) {
    if (hardlink) {
        MIR_label_t out = MIR_new_label(ctx);
        MIR_reg_t nei = MIR_new_func_reg(ctx, S.fn, MIR_T_I64, uniq(S, "hne").c_str());
        e2(S, MIR_MOV, R(nei), MB(MIR_T_I64, 0, S.nevaddr));
        e3(S, MIR_MUL, R(nei), R(nei), R(S.tsc));
        AP(S, MIR_new_insn(ctx, MIR_BGE, MIR_new_label_op(ctx, out), R(S.clkr), R(nei)));
        e2(S, MIR_MOV, R(S.t0), MB(MIR_T_P, offsetof(arm_hot_ctx, entries), S.cpu));
        e2(S, MIR_MOV, R(S.t1), MB(MIR_T_U32, ((target & (table_span - 1)) >> 2) * 4, S.t0));
        AP(S, MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, out), R(S.t1), I(0)));
        AP(S, MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, out), R(S.t1), I(ENTRY_NOJIT)));
        e2(S, MIR_MOV, R(S.rr), MB(MIR_T_P, offsetof(arm_hot_ctx, code_base), S.cpu));
        e3(S, MIR_ADD, R(S.rr), R(S.rr), R(S.t1));
        e3(S, MIR_ADD, R(S.rr), R(S.rr), I(-1));
        AP(S, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, S.ret_lab)));
        AP(S, out);
    }
    e2(S, MIR_MOV, R(S.rr), I(0));
    AP(S, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, S.ret_lab)));
}

template<armtype cpukind>
std::string arm32_mir<cpukind>::uniq(emit_state &S, const char *stem) {
    return std::string(stem) + std::to_string(S.pc) + "_" + std::to_string(uniq_n++);
}

template<armtype cpukind>
void arm32_mir<cpukind>::flush_icount(emit_state &S) {
    if (!hot.icount || !S.pending_icount) { S.pending_icount = 0; return; }
    e2(S, MIR_MOV, R(S.t0), MB(MIR_T_I64, 0, S.icaddr));
    e3(S, MIR_ADD, R(S.t0), R(S.t0), I(S.pending_icount));
    e2(S, MIR_MOV, MB(MIR_T_I64, 0, S.icaddr), R(S.t0));
    S.pending_icount = 0;
}

template<armtype cpukind>
MIR_label_t arm32_mir<cpukind>::emit_cond_guard(emit_state &S, u32 cond) {
    if (cond == 14) return nullptr; // AL
    flush_charge(S); flush_icount(S);
    need_flags(S);
    MIR_label_t skip = MIR_new_label(ctx);
    auto BT = [&](MIR_insn_code_t c, MIR_op_t a, MIR_op_t b) {
        AP(S, MIR_new_insn(ctx, c, MIR_new_label_op(ctx, skip), a, b));
    };
    switch (cond) {
        case 0: BT(MIR_BEQ, R(S.rz), I(0)); break; // EQ: Z==1
        case 1: BT(MIR_BNE, R(S.rz), I(0)); break; // NE
        case 2: BT(MIR_BEQ, R(S.rc), I(0)); break; // CS
        case 3: BT(MIR_BNE, R(S.rc), I(0)); break; // CC
        case 4: BT(MIR_BEQ, R(S.rn), I(0)); break; // MI
        case 5: BT(MIR_BNE, R(S.rn), I(0)); break; // PL
        case 6: BT(MIR_BEQ, R(S.rv), I(0)); break; // VS
        case 7: BT(MIR_BNE, R(S.rv), I(0)); break; // VC
        case 8:  e3(S, MIR_AND, R(S.t0), R(S.rc), R(S.rz)); // HI: C&&!Z
                 e3(S, MIR_XOR, R(S.t0), R(S.rc), R(S.t0));
                 BT(MIR_BEQ, R(S.t0), I(0)); break;
        case 9:  e3(S, MIR_XOR, R(S.t0), R(S.rz), I(1)); // LS: !C||Z
                 e3(S, MIR_AND, R(S.t0), R(S.t0), R(S.rc));
                 BT(MIR_BNE, R(S.t0), I(0)); break;
        case 10: BT(MIR_BNE, R(S.rn), R(S.rv)); break; // GE: N==V
        case 11: BT(MIR_BEQ, R(S.rn), R(S.rv)); break; // LT
        case 12: e3(S, MIR_XOR, R(S.t0), R(S.rn), R(S.rv)); // GT: !Z && N==V
                 e3(S, MIR_OR, R(S.t0), R(S.t0), R(S.rz));
                 BT(MIR_BNE, R(S.t0), I(0)); break;
        case 13: e3(S, MIR_XOR, R(S.t0), R(S.rn), R(S.rv)); // LE
                 e3(S, MIR_OR, R(S.t0), R(S.t0), R(S.rz));
                 BT(MIR_BEQ, R(S.t0), I(0)); break;
        default: return nullptr;
    }
    return skip;
}

// R15: fetch-ahead = ins addr + 8.
template<armtype cpukind>
void arm32_mir<cpukind>::set_pc_exit(emit_state &S, u32 fetch_ahead_pc) {
    set_guest(S, 15, I(fetch_ahead_pc));
}

template<armtype cpukind>
void arm32_mir<cpukind>::emit_interp_one(emit_state &S, u32 opc) {
    flush_charge(S); flush_icount(S);
    set_guest(S, 15, I(S.pc + 8));
    writeback_flags_keep(S);
    writeback_guest(S);
    clk_sync_call(S);
    MIR_op_t args[4] = {MIR_new_ref_op(ctx, S.proto_i), MIR_new_ref_op(ctx, S.imp_i),
                         R(S.cpu), I(opc)};
    AP(S, MIR_new_insn_arr(ctx, MIR_CALL, 4, args));
    e2(S, MIR_MOV, R(S.rr), I(0));
    AP(S, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, S.ret_lab)));
}

template<armtype cpukind>
MIR_op_t arm32_mir<cpukind>::I_op64(emit_state &S) { e2(S, MIR_MOV, R(S.a0), I(32)); return R(S.a0); }

template<armtype cpukind>
void arm32_mir<cpukind>::clk_sync_call(emit_state &S) { e2(S, MIR_MOV, MB(MIR_T_I64, 0, S.clkaddr), R(S.clkr)); }
template<armtype cpukind>
void arm32_mir<cpukind>::clk_reload(emit_state &S) { e2(S, MIR_MOV, R(S.clkr), MB(MIR_T_I64, 0, S.clkaddr)); }

template<armtype cpukind>
void arm32_mir<cpukind>::emit_slow_read(emit_state &S, MIR_reg_t addr, u32 sz, MIR_reg_t out) {
    clk_sync_call(S);
    MIR_op_t args[6] = {MIR_new_ref_op(ctx, S.proto_r), MIR_new_ref_op(ctx, S.imp_r),
                         R(out), R(S.cpu), R(addr), I(sz)};
    AP(S, MIR_new_insn_arr(ctx, MIR_CALL, 6, args));
    clk_reload(S);
}

template<armtype cpukind>
void arm32_mir<cpukind>::emit_slow_write(emit_state &S, MIR_reg_t addr, MIR_reg_t val, u32 sz) {
    clk_sync_call(S);
    MIR_op_t args[6] = {MIR_new_ref_op(ctx, S.proto_w), MIR_new_ref_op(ctx, S.imp_w),
                         R(S.cpu), R(addr), R(val), I(sz)};
    AP(S, MIR_new_insn_arr(ctx, MIR_CALL, 6, args));
    clk_reload(S);
}

template<armtype cpukind>
void arm32_mir<cpukind>::writeback_flags_keep(emit_state &S) {
    bool was = S.flags_live;
    writeback_flags(S);
    S.flags_live = was;
}

template<armtype cpukind>
std::string arm32_mir<cpukind>::uniq_mod() { return "am" + std::to_string(uniq_n++); }

} // namespace ARM32
