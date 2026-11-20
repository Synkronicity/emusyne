#pragma once

#include "arm32_mir.h"

namespace ARM32 {

template<armtype cpukind>
void *arm32_mir<cpukind>::compile_block(u32 start_pc, const u8 *ram) {
#if defined(DC_ARM_JIT_BAILALL) && DC_ARM_JIT_BAILALL
    blocks_bailed++; return nullptr;
#else
    MIR_module_t mod = MIR_new_module(ctx, uniq_mod().c_str());
    MIR_type_t u32t = MIR_T_I32;
    emit_state S{};
    S.proto_r = MIR_new_proto(ctx, uniq_mod().c_str(), 1, &u32t, 3, MIR_T_P, "c", MIR_T_I64, "a", MIR_T_I64, "s");
    S.proto_w = MIR_new_proto(ctx, uniq_mod().c_str(), 0, nullptr, 4, MIR_T_P, "c", MIR_T_I64, "a", MIR_T_I64, "v", MIR_T_I64, "s");
    S.imp_r = MIR_new_import(ctx, "arm_slow_r");
    S.imp_w = MIR_new_import(ctx, "arm_slow_w");
    S.imp_mc = MIR_new_import(ctx, "arm_mul_chg");
    S.proto_i = MIR_new_proto(ctx, uniq_mod().c_str(), 0, nullptr, 2, MIR_T_P, "c", MIR_T_I64, "o");
    S.imp_i = MIR_new_import(ctx, "arm_interp_one");
    S.proto_m = MIR_new_proto(ctx, uniq_mod().c_str(), 0, nullptr, 1, MIR_T_P, "c");
    S.imp_m = MIR_new_import(ctx, "arm_msr_exit");
    MIR_type_t rett = MIR_T_P;
    S.fi = MIR_new_func(ctx, uniq_mod().c_str(), 1, &rett, 1, MIR_T_P, "cpu");
    S.fn = S.fi->u.func;
    S.cpu = MIR_reg(ctx, "cpu", S.fn);
    auto NR = [&](const char *nm) { return MIR_new_func_reg(ctx, S.fn, MIR_T_I64, nm); };
    S.ramr = NR("ramr"); S.rn = NR("fN"); S.rz = NR("fZ"); S.rc = NR("fC"); S.rv = NR("fV");
    S.t0 = NR("t0"); S.t1 = NR("t1"); S.t2 = NR("t2"); S.t3 = NR("t3"); S.a0 = NR("a0");
    e2(S, MIR_MOV, R(S.ramr), MB(MIR_T_I64, offsetof(arm_hot_ctx, ram), S.cpu));
    S.hotr = NR("hotr");
    e2(S, MIR_MOV, R(S.hotr), MB(MIR_T_I64, offsetof(arm_hot_ctx, regs), S.cpu));
    S.clkaddr = NR("clkaddr");
    e2(S, MIR_MOV, R(S.clkaddr), MB(MIR_T_I64, offsetof(arm_hot_ctx, clock), S.cpu));
    S.nevaddr = NR("nevaddr");
    e2(S, MIR_MOV, R(S.nevaddr), MB(MIR_T_I64, offsetof(arm_hot_ctx, next_event), S.cpu));
    if (hot.icount) {
        S.icaddr = NR("icaddr");
        e2(S, MIR_MOV, R(S.icaddr), MB(MIR_T_I64, offsetof(arm_hot_ctx, icount), S.cpu));
    }
    S.clkr = NR("clkr");
    e2(S, MIR_MOV, R(S.clkr), MB(MIR_T_I64, 0, S.clkaddr));
    S.tsc = NR("tsc");
    e2(S, MIR_MOV, R(S.tsc), I(L.clock_scale));
    S.rr = NR("rr");
    S.ret_lab = MIR_new_label(ctx);
    S.head = MIR_new_label(ctx);
    AP(S, S.head);

    bool ok = true, ended = false;
    u32 n = 0;
    for (; n < max_block && !ended; n++) {
        S.pc = start_pc + n * 4;
        u32 opc; std::memcpy(&opc, ram + (S.pc & (table_span - 1)), 4);
        u32 cond = opc >> 28;
        if (cond == 15) { S.pending_charge += L.fetch_charge; S.pending_icount++; continue; } // NV: no-op
        AIK::ins_kind kind = decode_arm32<cpukind>(((opc >> 4) & 15) | ((opc >> 16) & 0xFF0));
        S.pending_charge += L.fetch_charge;
        S.pending_icount++;
        MIR_label_t skip = emit_cond_guard(S, cond);
        switch (kind) {
            case AIK::MRS:
                ok = emit_mrs(S, opc);
                break;
            case AIK::MSR_reg:
            case AIK::MSR_imm:
                ok = emit_msr(S, opc, kind == AIK::MSR_imm);
                break;
            case AIK::data_proc_immediate:
            case AIK::data_proc_immediate_shift:
            case AIK::data_proc_register_shift:
                ok = emit_data_proc(S, opc);
                if (ok && ((opc >> 12) & 0xF) == 15 && !(((opc >> 21) & 0xF) >= 8 && ((opc >> 21) & 0xF) <= 11)) {
                    flush_charge(S); flush_icount(S);
                    MIR_label_t lab = MIR_new_label(ctx);
                    AP(S, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, lab)));
                    S.dexits.push_back({lab, 0, false, 0, false});
                    if (!skip) ended = true;
                }
                break;
            case AIK::LDR_STR_immediate_offset:
            case AIK::LDR_STR_register_offset:
                ok = emit_ldr_str(S, opc);
                break;
            case AIK::LDM_STM:
                ok = emit_ldm_stm(S, opc);
                break;
            case AIK::MUL_MLA:
                ok = emit_mul_mla(S, opc);
                break;
            case AIK::B_BL:
                emit_b_bl(S, opc, start_pc);
                if (!skip) ended = true;
                break;
            default:
                ok = false;
                break;
        }
        if (!ok) {
            emit_interp_one(S, opc);
            ok = true;
            if (!skip) ended = true;
        }
        if (skip) AP(S, skip);
    }
    if (ok && !ended) { // PC = fetch-ahead of the next instruction
        set_pc_exit(S, start_pc + n * 4 + 8);
        flush_charge(S); flush_icount(S); clk_sync_call(S);
        writeback_flags_keep(S);
        writeback_guest(S);
        emit_link_ret(S, start_pc + n * 4);
    }
    for (auto &dx : S.dexits) {
        AP(S, dx.lab);
        clk_sync_call(S);
        writeback_flags_keep(S);
        writeback_guest(S);
        if (dx.is_msr) {
            // R15 = fetch-ahead of the NEXT instruction
            e2(S, MIR_MOV, MB(MIR_T_U32, 15 * 4, S.hotr), I(dx.pc + 12));
            MIR_op_t args[3] = {MIR_new_ref_op(ctx, S.proto_m), MIR_new_ref_op(ctx, S.imp_m),
                                 R(S.cpu)};
            AP(S, MIR_new_insn_arr(ctx, MIR_CALL, 3, args));
        }
        if (dx.has_target) emit_link_ret(S, dx.target);
        else {
            e2(S, MIR_MOV, R(S.rr), I(0));
            AP(S, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, S.ret_lab)));
        }
    }
    AP(S, S.ret_lab);
    AP(S, MIR_new_ret_insn(ctx, 1, R(S.rr)));
    MIR_finish_func(ctx);
    MIR_finish_module(ctx);
    last_block_words = n;
    if (!ok || n == 0) { blocks_bailed++; S.pending_icount = 0; return nullptr; }
    MIR_load_module(ctx, mod);
    MIR_load_external(ctx, "arm_slow_r", reinterpret_cast<void *>(L.slow_read));
    MIR_load_external(ctx, "arm_slow_w", reinterpret_cast<void *>(L.slow_write));
    MIR_load_external(ctx, "arm_mul_chg", reinterpret_cast<void *>(L.mul_charge));
    MIR_load_external(ctx, "arm_interp_one", reinterpret_cast<void *>(L.interp_one));
    MIR_load_external(ctx, "arm_msr_exit", reinterpret_cast<void *>(L.msr_exit));
#ifdef DC_ARM_JIT_DISASM
    bool dump = static_cast<u32>(DC_ARM_JIT_DISASM) == start_pc;
    if (dump) {
        fprintf(stderr, "[arm-jit-disasm] block %08x (%u ins)\n", start_pc, n);
        MIR_gen_set_debug_file(ctx, stderr); MIR_gen_set_debug_level(ctx, 2);
    }
#endif
    MIR_link(ctx, MIR_set_gen_interface, nullptr);
    void *native = MIR_gen(ctx, S.fi);
#ifdef DC_ARM_JIT_DISASM
    if (dump) {
        MIR_gen_set_debug_level(ctx, 0); MIR_gen_set_debug_file(ctx, nullptr);
    }
#endif
    blocks_compiled++;
    return native;
#endif
}

} // namespace ARM32
