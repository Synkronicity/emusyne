#pragma once
#include "compiler.h"

namespace SH4 {

inline void *sh4_mir::build_driver(const sh4_mir_layout &layout, const sh4_mir_dispatch &dispatch) {
    if (!ctx) init();
    MIR_module_t mod = MIR_new_module(ctx, "sh4drvmod");
    MIR_type_t pt = MIR_T_P;
    MIR_item_t plk = MIR_new_proto(ctx, "sh4drvlk", 1, &pt, 1, MIR_T_P, "cpu");
    MIR_item_t func_item = MIR_new_func(ctx, "sh4driver", 0, nullptr, 2, MIR_T_P, "cpu", MIR_T_P, "entry");
    MIR_func_t func = func_item->u.func;
    MIR_reg_t arg = MIR_reg(ctx, "cpu", func);
    MIR_reg_t earg = MIR_reg(ctx, "entry", func);
    MIR_reg_t gcpu = MIR_new_global_func_reg(ctx, func, MIR_T_I64, "gcpu", SH4_JIT_HR_CPU);
    MIR_reg_t gret = MIR_new_global_func_reg(ctx, func, MIR_T_I64, "gret", SH4_JIT_HR_RET);
    u32 npin = regpin < sh4_rpin_max ? regpin : sh4_rpin_max;
    MIR_reg_t grp[SH4_JIT_REGPIN_MAX + 1];
    for (u32 i = 0; i < npin; i++) {
        char rn[8];
        snprintf(rn, sizeof rn, "gR%u", sh4_rpin_base + i);
        grp[i] = MIR_new_global_func_reg(ctx, func, MIR_T_I64, rn, sh4_rpin_hr[i]);
    }
    MIR_reg_t tmp = MIR_new_func_reg(ctx, func, MIR_T_I64, "t"), tfn = MIR_new_func_reg(ctx, func, MIR_T_I64, "tfn");
    auto new_reg = [&](const char *nm) { return MIR_new_func_reg(ctx, func, MIR_T_I64, nm); };
    MIR_reg_t cb = new_reg("cb"), s = new_reg("s"), pc = new_reg("pc"), off = new_reg("off"), so = new_reg("so"), fpscr = new_reg("fpscr"),
              slice = new_reg("slice"), bsl = new_reg("bsl"), jva = new_reg("jva"), code = new_reg("code");
#if !SH4_SMC_FLUSH_ONLY
    MIR_reg_t bspan = new_reg("bspan"), pend = new_reg("pend"), p0 = new_reg("p0"), npg = new_reg("npg"), pv = new_reg("pv"), v0 = new_reg("v0");
#endif
    MIR_label_t Lloop = MIR_new_label(ctx), Lslow = MIR_new_label(ctx), Lhit = MIR_new_label(ctx), Lret = MIR_new_label(ctx);
    auto append = [&](MIR_insn_t i) { MIR_append_insn(ctx, func_item, i); };
    auto reg_op = [&](MIR_reg_t r) { return MIR_new_reg_op(ctx, r); };
    auto int_op = [&](i64 v) { return MIR_new_int_op(ctx, v); };
    auto mem_op = [&](MIR_type_t ty, i64 disp, MIR_reg_t base, MIR_reg_t idx, i32 sc) { return MIR_new_mem_op(ctx, ty, disp, base, idx, sc); };
    auto emit2 = [&](MIR_insn_code_t c, MIR_op_t a, MIR_op_t b) { append(MIR_new_insn(ctx, c, a, b)); };
    auto emit3 = [&](MIR_insn_code_t c, MIR_op_t a, MIR_op_t b, MIR_op_t d) { append(MIR_new_insn(ctx, c, a, b, d)); };
    auto branch = [&](MIR_insn_code_t c, MIR_label_t target, MIR_op_t a, MIR_op_t b) { append(MIR_new_insn(ctx, c, MIR_new_label_op(ctx, target), a, b)); };
    emit2(MIR_MOV, reg_op(gcpu), reg_op(arg));
    for (u32 i = 0; i < npin; i++) emit2(MIR_MOV, reg_op(grp[i]), mem_op(MIR_T_I32, layout.r + static_cast<i64>(sh4_rpin_base + i) * 4, gcpu, 0, 1));
    emit2(MIR_LADDR, reg_op(tmp), MIR_new_label_op(ctx, Lloop));
    emit2(MIR_MOV, reg_op(gret), reg_op(tmp));
    append(MIR_new_insn(ctx, MIR_JMPI, reg_op(earg)));
    append(Lloop);
    emit2(MIR_MOV, reg_op(tmp), mem_op(MIR_T_I64, layout.mc_ptr, gcpu, 0, 1));
    emit2(MIR_MOV, reg_op(tmp), mem_op(MIR_T_I64, 0, tmp, 0, 1));
    emit2(MIR_MOV, reg_op(tfn), mem_op(MIR_T_I64, layout.sched_ptr, gcpu, 0, 1));
    emit2(MIR_MOV, reg_op(tfn), mem_op(MIR_T_I64, layout.net_off, tfn, 0, 1));
    branch(MIR_BGE, Lret, reg_op(tmp), reg_op(tfn));
    // The ifetch translation mutates architectural MMU state: ITLB refills, MMUCR.lrui on every
    // ITLB hit, MMUCR.urc on ITLB miss.
    MIR_label_t Lfast = MIR_new_label(ctx);
    emit2(MIR_MOV, reg_op(tmp), mem_op(MIR_T_U8, dispatch.mmu_on, gcpu, 0, 1));
    branch(MIR_BEQ, Lfast, reg_op(tmp), int_op(0));
    emit2(MIR_MOV, reg_op(tmp), mem_op(MIR_T_U8, dispatch.nofast, gcpu, 0, 1));
    branch(MIR_BNE, Lslow, reg_op(tmp), int_op(0));
    append(Lfast);
    MIR_label_t Lvamap = MIR_new_label(ctx);
    MIR_label_t Lleg_miss = vamap_on ? Lvamap : Lslow;
    emit2(MIR_MOV, reg_op(cb), mem_op(MIR_T_I64, dispatch.cur_block, gcpu, 0, 1));
    branch(MIR_BEQ, Lslow, reg_op(cb), int_op(0));
    emit2(MIR_MOV, reg_op(pc), mem_op(MIR_T_U32, layout.pc, gcpu, 0, 1));
    emit3(MIR_AND, reg_op(off), reg_op(pc), int_op(0x00FF'FFFF));
    auto emit_leg = [&](i64 slot_off, MIR_label_t Lmiss) {
        emit2(MIR_MOV, reg_op(s), mem_op(MIR_T_I64, slot_off, cb, 0, 1));
        branch(MIR_BEQ, Lmiss, reg_op(s), int_op(0));
        emit2(MIR_MOV, reg_op(so), mem_op(MIR_T_U32, dispatch.b_start_off, s, 0, 1));
        branch(MIR_BNE, Lmiss, reg_op(so), reg_op(off));
        MIR_label_t Lsliceok2 = MIR_new_label(ctx);
        emit2(MIR_MOV, reg_op(bsl), mem_op(MIR_T_U8, dispatch.b_sens, s, 0, 1));
        branch(MIR_BEQ, Lsliceok2, reg_op(bsl), int_op(0));
        emit2(MIR_MOV, reg_op(fpscr), mem_op(MIR_T_U32, dispatch.fpscr, gcpu, 0, 1));
        emit3(MIR_URSH, reg_op(slice), reg_op(fpscr), int_op(19));
        emit3(MIR_AND, reg_op(slice), reg_op(slice), int_op(3));
        emit2(MIR_MOV, reg_op(bsl), mem_op(MIR_T_U8, dispatch.b_slice, s, 0, 1));
        branch(MIR_BNE, Lmiss, reg_op(bsl), reg_op(slice));
        append(Lsliceok2);
        emit2(MIR_MOV, reg_op(jva), mem_op(MIR_T_U32, dispatch.b_jit_va, s, 0, 1));
        branch(MIR_BNE, Lmiss, reg_op(jva), reg_op(pc));
        MIR_label_t Lfdok = MIR_new_label(ctx);
        emit2(MIR_MOV, reg_op(bsl), mem_op(MIR_T_U8, dispatch.b_has_fpu, s, 0, 1));
        branch(MIR_BEQ, Lfdok, reg_op(bsl), int_op(0));
        emit2(MIR_MOV, reg_op(tmp), mem_op(MIR_T_U32, dispatch.sr, gcpu, 0, 1));
        emit3(MIR_AND, reg_op(tmp), reg_op(tmp), int_op(0x8000));
        branch(MIR_BNE, Lmiss, reg_op(tmp), int_op(0));
        append(Lfdok);
    };
    emit_leg(dispatch.b_link_next, Lleg_miss);
#if SH4_SMC_FLUSH_ONLY
#else
    emit2(MIR_MOV, reg_op(bspan), mem_op(MIR_T_U32, dispatch.b_byte_span, s, 0, 1));
    emit3(MIR_ADD, reg_op(pend), reg_op(so), reg_op(bspan));
    emit3(MIR_SUB, reg_op(pend), reg_op(pend), int_op(1));
    emit3(MIR_URSH, reg_op(pend), reg_op(pend), int_op(12));
    emit3(MIR_URSH, reg_op(p0), reg_op(so), int_op(12));
    emit2(MIR_MOV, reg_op(pv), mem_op(MIR_T_U32, dispatch.page_ver, gcpu, p0, 4));
    emit2(MIR_MOV, reg_op(v0), mem_op(MIR_T_U32, dispatch.b_ver0, s, 0, 1));
    branch(MIR_BNE, Lslow, reg_op(pv), reg_op(v0));
    branch(MIR_BEQ, Lhit, reg_op(pend), reg_op(p0));
    emit3(MIR_SUB, reg_op(npg), reg_op(pend), reg_op(p0));
    branch(MIR_BGT, Lslow, reg_op(npg), int_op(1));
    emit2(MIR_MOV, reg_op(pv), mem_op(MIR_T_U32, dispatch.page_ver, gcpu, pend, 4));
    emit2(MIR_MOV, reg_op(v0), mem_op(MIR_T_U32, dispatch.b_ver0 + 4, s, 0, 1));
    branch(MIR_BNE, Lslow, reg_op(pv), reg_op(v0));
#endif
    append(Lhit);
#ifdef DC_DIAG_JIT
    emit2(MIR_MOV, reg_op(tmp), mem_op(MIR_T_I64, dispatch.drv_fast, gcpu, 0, 1));
    emit3(MIR_ADD, reg_op(tmp), reg_op(tmp), int_op(1));
    emit2(MIR_MOV, mem_op(MIR_T_I64, dispatch.drv_fast, gcpu, 0, 1), reg_op(tmp));
#endif
    emit2(MIR_MOV, mem_op(MIR_T_I64, dispatch.cur_block, gcpu, 0, 1), reg_op(s));
    emit2(MIR_MOV, reg_op(code), mem_op(MIR_T_I64, dispatch.b_native_fi, s, 0, 1));
    append(MIR_new_insn(ctx, MIR_JMPI, reg_op(code)));
    if (vamap_on) {
        append(Lvamap);
        emit2(MIR_MOV, reg_op(tmp), mem_op(MIR_T_U8, dispatch.mmu_on, gcpu, 0, 1));
        branch(MIR_BEQ, Lslow, reg_op(tmp), int_op(0));
        emit3(MIR_URSH, reg_op(tmp), reg_op(pc), int_op(1));
        emit3(MIR_AND, reg_op(tmp), reg_op(tmp), int_op(static_cast<i64>(vamap_mask)));
        emit3(MIR_LSH, reg_op(so), reg_op(tmp), int_op(3));
        emit3(MIR_LSH, reg_op(jva), reg_op(tmp), int_op(4));
        emit3(MIR_ADD, reg_op(so), reg_op(so), reg_op(jva));
        emit2(MIR_MOV, reg_op(tmp), int_op(reinterpret_cast<i64>(vamap_base)));
        emit3(MIR_ADD, reg_op(tmp), reg_op(tmp), reg_op(so));
        emit2(MIR_MOV, reg_op(s), mem_op(MIR_T_I64, 0, tmp, 0, 1));
        branch(MIR_BEQ, Lslow, reg_op(s), int_op(0));
        emit2(MIR_MOV, reg_op(so), mem_op(MIR_T_U32, 8, tmp, 0, 1));
        branch(MIR_BNE, Lslow, reg_op(so), reg_op(pc));
        // P1/P2 (0x8000'0000-0xBFFF'FFFF) is untranslated by architecture: no TLB, no ASID.
        MIR_label_t Lvkey = MIR_new_label(ctx);
        emit3(MIR_SUB, reg_op(so), reg_op(pc), int_op(0x8000'0000ll));
        append(MIR_new_insn(ctx, MIR_UBLT, MIR_new_label_op(ctx, Lvkey), reg_op(so), int_op(0x4000'0000ll)));
        emit2(MIR_MOV, reg_op(so), mem_op(MIR_T_U32, 12, tmp, 0, 1));
        emit2(MIR_MOV, reg_op(jva), mem_op(MIR_T_U32, dispatch.tlb_epoch, gcpu, 0, 1));
        branch(MIR_BNE, Lslow, reg_op(so), reg_op(jva));
        emit2(MIR_MOV, reg_op(so), mem_op(MIR_T_U16, 16, tmp, 0, 1));
        emit2(MIR_MOV, reg_op(jva), mem_op(MIR_T_U32, dispatch.pteh, gcpu, 0, 1));
        emit3(MIR_AND, reg_op(jva), reg_op(jva), int_op(0xFF));
        branch(MIR_BNE, Lslow, reg_op(so), reg_op(jva));
        append(Lvkey);
        emit2(MIR_MOV, reg_op(jva), mem_op(MIR_T_U32, dispatch.b_jit_va, s, 0, 1));
        branch(MIR_BNE, Lslow, reg_op(jva), reg_op(pc));
        emit2(MIR_MOV, reg_op(bsl), mem_op(MIR_T_U8, dispatch.b_jit_state, s, 0, 1));
        branch(MIR_BNE, Lslow, reg_op(bsl), int_op(1));
        emit2(MIR_MOV, reg_op(bsl), mem_op(MIR_T_U8, dispatch.b_valid, s, 0, 1));
        branch(MIR_BEQ, Lslow, reg_op(bsl), int_op(0));
        MIR_label_t Lvs = MIR_new_label(ctx);
        emit2(MIR_MOV, reg_op(bsl), mem_op(MIR_T_U8, dispatch.b_sens, s, 0, 1));
        branch(MIR_BEQ, Lvs, reg_op(bsl), int_op(0));
        emit2(MIR_MOV, reg_op(fpscr), mem_op(MIR_T_U32, dispatch.fpscr, gcpu, 0, 1));
        emit3(MIR_URSH, reg_op(slice), reg_op(fpscr), int_op(19));
        emit3(MIR_AND, reg_op(slice), reg_op(slice), int_op(3));
        emit2(MIR_MOV, reg_op(bsl), mem_op(MIR_T_U8, dispatch.b_slice, s, 0, 1));
        branch(MIR_BNE, Lslow, reg_op(bsl), reg_op(slice));
        append(Lvs);
        MIR_label_t Lvf = MIR_new_label(ctx);
        emit2(MIR_MOV, reg_op(bsl), mem_op(MIR_T_U8, dispatch.b_has_fpu, s, 0, 1));
        branch(MIR_BEQ, Lvf, reg_op(bsl), int_op(0));
        emit2(MIR_MOV, reg_op(so), mem_op(MIR_T_U32, dispatch.sr, gcpu, 0, 1));
        emit3(MIR_AND, reg_op(so), reg_op(so), int_op(0x8000));
        branch(MIR_BNE, Lslow, reg_op(so), int_op(0));
        append(Lvf);
        MIR_label_t Lvcp = MIR_new_label(ctx);
        emit2(MIR_MOV, reg_op(bsl), mem_op(MIR_T_U8, dispatch.b_code_prot, s, 0, 1));
        branch(MIR_BNE, Lvcp, reg_op(bsl), int_op(0));
        emit2(MIR_MOV, reg_op(so), mem_op(MIR_T_U32, dispatch.b_verified_gen, s, 0, 1));
        emit2(MIR_MOV, reg_op(jva), mem_op(MIR_T_U32, dispatch.ici_gen, gcpu, 0, 1));
        branch(MIR_BNE, Lslow, reg_op(so), reg_op(jva));
        append(Lvcp);
#ifdef DC_DIAG_JIT
        emit2(MIR_MOV, reg_op(tmp), mem_op(MIR_T_I64, dispatch.vamap_hits, gcpu, 0, 1));
        emit3(MIR_ADD, reg_op(tmp), reg_op(tmp), int_op(1));
        emit2(MIR_MOV, mem_op(MIR_T_I64, dispatch.vamap_hits, gcpu, 0, 1), reg_op(tmp));
#endif
        emit2(MIR_MOV, mem_op(MIR_T_I64, dispatch.cur_block, gcpu, 0, 1), reg_op(s));
        emit2(MIR_MOV, reg_op(code), mem_op(MIR_T_I64, dispatch.b_native_fi, s, 0, 1));
        append(MIR_new_insn(ctx, MIR_JMPI, reg_op(code)));
    }
    append(Lslow);
    emit2(MIR_MOV, reg_op(tfn), int_op(reinterpret_cast<i64>(link_resolve)));
    for (u32 i = SH4_JIT_RPIN_NCALLEE; i < npin; i++) emit2(MIR_MOV, mem_op(MIR_T_I32, layout.r + static_cast<i64>(sh4_rpin_base + i) * 4, gcpu, 0, 1), reg_op(grp[i]));
    append(MIR_new_call_insn(ctx, 4, MIR_new_ref_op(ctx, plk), reg_op(tfn), reg_op(tmp), reg_op(gcpu)));
    for (u32 i = SH4_JIT_RPIN_NCALLEE; i < npin; i++) emit2(MIR_MOV, reg_op(grp[i]), mem_op(MIR_T_I32, layout.r + static_cast<i64>(sh4_rpin_base + i) * 4, gcpu, 0, 1));
    branch(MIR_BEQ, Lret, reg_op(tmp), int_op(0));
    append(MIR_new_insn(ctx, MIR_JMPI, reg_op(tmp)));
    append(Lret);
    for (u32 i = 0; i < npin; i++) emit2(MIR_MOV, mem_op(MIR_T_I32, layout.r + static_cast<i64>(sh4_rpin_base + i) * 4, gcpu, 0, 1), reg_op(grp[i]));
    append(MIR_new_ret_insn(ctx, 0));
    MIR_finish_func(ctx);
    MIR_finish_module(ctx);
    MIR_load_module(ctx, mod);
    MIR_link(ctx, MIR_set_gen_interface, nullptr);
    return MIR_gen(ctx, func_item);
}

#if SH4_EPI_SHARE
inline void *sh4_mir::build_epi_handler(const sh4_mir_layout &layout, const sh4_mir_dispatch &dispatch) {
    if (!ctx) init();
    MIR_module_t mod = MIR_new_module(ctx, "sh4epimod");
    MIR_item_t func_item = MIR_new_func(ctx, "sh4epish", 0, nullptr, 0);
    MIR_func_t func = func_item->u.func;
    MIR_reg_t gcpu = MIR_new_global_func_reg(ctx, func, MIR_T_I64, "gcpu", SH4_JIT_HR_CPU);
    MIR_reg_t gret = MIR_new_global_func_reg(ctx, func, MIR_T_I64, "gret", SH4_JIT_HR_RET);
    MIR_reg_t gnext = MIR_new_global_func_reg(ctx, func, MIR_T_I64, "gnext", SH4_JIT_HR_NEXT);
    u32 npin = regpin < sh4_rpin_max ? regpin : sh4_rpin_max;
    for (u32 i = 0; i < npin; i++) {
        char rn[8];
        snprintf(rn, sizeof rn, "gR%u", sh4_rpin_base + i);
        MIR_new_global_func_reg(ctx, func, MIR_T_I64, rn, sh4_rpin_hr[i]);
    }
    auto new_reg = [&](const char *nm) { return MIR_new_func_reg(ctx, func, MIR_T_I64, nm); };
    MIR_reg_t t0 = new_reg("t0"), t1 = new_reg("t1"), t2 = new_reg("t2"), pc = new_reg("pc"), cb = new_reg("cb");
    auto append = [&](MIR_insn_t i) { MIR_append_insn(ctx, func_item, i); };
    auto reg_op = [&](MIR_reg_t r) { return MIR_new_reg_op(ctx, r); };
    auto int_op = [&](i64 v) { return MIR_new_int_op(ctx, v); };
    auto mem_op = [&](MIR_type_t ty, i64 disp, MIR_reg_t base) { return MIR_new_mem_op(ctx, ty, disp, base, 0, 1); };
    auto emit2 = [&](MIR_insn_code_t c, MIR_op_t a, MIR_op_t b) { append(MIR_new_insn(ctx, c, a, b)); };
    auto emit3 = [&](MIR_insn_code_t c, MIR_op_t a, MIR_op_t b, MIR_op_t d) { append(MIR_new_insn(ctx, c, a, b, d)); };
    auto branch = [&](MIR_insn_code_t c, MIR_label_t target, MIR_op_t a, MIR_op_t b) { append(MIR_new_insn(ctx, c, MIR_new_label_op(ctx, target), a, b)); };
    MIR_label_t Lout = MIR_new_label(ctx);
    emit2(MIR_MOV, reg_op(gnext), reg_op(gret));
    emit2(MIR_MOV, reg_op(t0), mem_op(MIR_T_I64, layout.mc_ptr, gcpu));
    emit2(MIR_MOV, reg_op(t0), mem_op(MIR_T_I64, 0, t0));
    emit2(MIR_MOV, reg_op(t1), mem_op(MIR_T_I64, layout.sched_ptr, gcpu));
    emit2(MIR_MOV, reg_op(t1), mem_op(MIR_T_I64, layout.net_off, t1));
    branch(MIR_BGE, Lout, reg_op(t0), reg_op(t1));
    emit2(MIR_MOV, reg_op(cb), mem_op(MIR_T_I64, dispatch.cur_block, gcpu));
    branch(MIR_BEQ, Lout, reg_op(cb), int_op(0));
    emit2(MIR_MOV, reg_op(pc), mem_op(MIR_T_U32, layout.pc, gcpu));
    auto edge = [&](i32 i, MIR_label_t Lnext) {
        emit2(MIR_MOV, reg_op(t1), mem_op(MIR_T_I64, dispatch.b_edge_block + i * 8, cb));
        branch(MIR_BEQ, Lnext, reg_op(t1), int_op(0));
        emit2(MIR_MOV, reg_op(t0), mem_op(MIR_T_U32, dispatch.b_edge_va + i * 4, cb));
        branch(MIR_BNE, Lnext, reg_op(t0), reg_op(pc));
        MIR_label_t Lslok = MIR_new_label(ctx);
        emit2(MIR_MOV, reg_op(t0), mem_op(MIR_T_U8, dispatch.b_sens, t1));
        branch(MIR_BEQ, Lslok, reg_op(t0), int_op(0));
        emit2(MIR_MOV, reg_op(t0), mem_op(MIR_T_U32, dispatch.fpscr, gcpu));
        emit3(MIR_URSH, reg_op(t0), reg_op(t0), int_op(19));
        emit3(MIR_AND, reg_op(t0), reg_op(t0), int_op(3));
        emit2(MIR_MOV, reg_op(t2), mem_op(MIR_T_U8, dispatch.b_slice, t1));
        branch(MIR_BNE, Lout, reg_op(t2), reg_op(t0));
        append(Lslok);
        // FD: entering FPU code with SR.FD set must fault.
        MIR_label_t Lfdok = MIR_new_label(ctx);
        emit2(MIR_MOV, reg_op(t0), mem_op(MIR_T_U8, dispatch.b_has_fpu, t1));
        branch(MIR_BEQ, Lfdok, reg_op(t0), int_op(0));
        emit2(MIR_MOV, reg_op(t0), mem_op(MIR_T_U32, dispatch.sr, gcpu));
        emit3(MIR_AND, reg_op(t0), reg_op(t0), int_op(0x8000));
        branch(MIR_BEQ, Lfdok, reg_op(t0), int_op(0));
        emit2(MIR_MOV, reg_op(t0), mem_op(MIR_T_U8, dispatch.mmu_on, gcpu));
        branch(MIR_BNE, Lout, reg_op(t0), int_op(0));
        append(Lfdok);
        emit2(MIR_MOV, mem_op(MIR_T_I64, dispatch.cur_block, gcpu), reg_op(t1));
        emit2(MIR_MOV, reg_op(gnext), mem_op(MIR_T_I64, dispatch.b_native_fi, t1));
        append(MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lout)));
    };
    MIR_label_t Ls1 = MIR_new_label(ctx);
    edge(0, Ls1);
    append(Ls1);
    edge(1, Lout);
    append(Lout);
    append(MIR_new_insn(ctx, MIR_JRET, reg_op(gnext)));
    MIR_finish_func(ctx);
    MIR_finish_module(ctx);
    MIR_load_module(ctx, mod);
    MIR_link(ctx, MIR_set_gen_interface, nullptr);
    return MIR_gen(ctx, func_item);
}
#endif

}
