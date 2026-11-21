#pragma once
#include "compiler.h"

namespace SH4 {

inline void *sh4_mir::build_driver(const sh4_mir_layout &L, const sh4_mir_dispatch &D) {
    if (!ctx) init();
    MIR_module_t mod = MIR_new_module(ctx, "sh4drvmod");
    MIR_type_t pt = MIR_T_P;
    MIR_item_t plk = MIR_new_proto(ctx, "sh4drvlk", 1, &pt, 1, MIR_T_P, "cpu");
    MIR_item_t fi = MIR_new_func(ctx, "sh4driver", 0, nullptr, 2, MIR_T_P, "cpu", MIR_T_P, "entry");
    MIR_func_t fn = fi->u.func;
    MIR_reg_t arg = MIR_reg(ctx, "cpu", fn);
    MIR_reg_t earg = MIR_reg(ctx, "entry", fn);
    MIR_reg_t gcpu = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "gcpu", SH4_JIT_HR_CPU);
    MIR_reg_t gret = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "gret", SH4_JIT_HR_RET);
    u32 npin = regpin < sh4_rpin_max ? regpin : sh4_rpin_max;
    MIR_reg_t grp[SH4_JIT_REGPIN_MAX + 1];
    for (u32 i = 0; i < npin; i++) {
        char rn[8];
        snprintf(rn, sizeof rn, "gR%u", sh4_rpin_base + i);
        grp[i] = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, rn, sh4_rpin_hr[i]);
    }
    MIR_reg_t t = MIR_new_func_reg(ctx, fn, MIR_T_I64, "t"), tfn = MIR_new_func_reg(ctx, fn, MIR_T_I64, "tfn");
    auto NR = [&](const char *nm) { return MIR_new_func_reg(ctx, fn, MIR_T_I64, nm); };
    MIR_reg_t cb = NR("cb"), s = NR("s"), pc = NR("pc"), off = NR("off"), so = NR("so"), fpscr = NR("fpscr"),
              slice = NR("slice"), bsl = NR("bsl"), jva = NR("jva"), code = NR("code");
#if !SH4_SMC_FLUSH_ONLY
    MIR_reg_t bspan = NR("bspan"), pend = NR("pend"), p0 = NR("p0"), npg = NR("npg"), pv = NR("pv"), v0 = NR("v0");
#endif
    MIR_label_t Lloop = MIR_new_label(ctx), Lslow = MIR_new_label(ctx), Lhit = MIR_new_label(ctx), Lret = MIR_new_label(ctx);
    auto AP = [&](MIR_insn_t i) { MIR_append_insn(ctx, fi, i); };
    auto R = [&](MIR_reg_t r) { return MIR_new_reg_op(ctx, r); };
    auto I = [&](i64 v) { return MIR_new_int_op(ctx, v); };
    auto M = [&](MIR_type_t ty, i64 disp, MIR_reg_t base, MIR_reg_t idx, i32 sc) { return MIR_new_mem_op(ctx, ty, disp, base, idx, sc); };
    auto i2 = [&](MIR_insn_code_t c, MIR_op_t a, MIR_op_t b) { AP(MIR_new_insn(ctx, c, a, b)); };
    auto i3 = [&](MIR_insn_code_t c, MIR_op_t a, MIR_op_t b, MIR_op_t d) { AP(MIR_new_insn(ctx, c, a, b, d)); };
    auto BR = [&](MIR_insn_code_t c, MIR_label_t L2, MIR_op_t a, MIR_op_t b) { AP(MIR_new_insn(ctx, c, MIR_new_label_op(ctx, L2), a, b)); };
    i2(MIR_MOV, R(gcpu), R(arg));
    for (u32 i = 0; i < npin; i++) i2(MIR_MOV, R(grp[i]), M(MIR_T_I32, L.r + static_cast<i64>(sh4_rpin_base + i) * 4, gcpu, 0, 1));
    i2(MIR_LADDR, R(t), MIR_new_label_op(ctx, Lloop));
    i2(MIR_MOV, R(gret), R(t));
    AP(MIR_new_insn(ctx, MIR_JMPI, R(earg)));
    AP(Lloop);
    i2(MIR_MOV, R(t), M(MIR_T_I64, L.mc_ptr, gcpu, 0, 1));
    i2(MIR_MOV, R(t), M(MIR_T_I64, 0, t, 0, 1));
    i2(MIR_MOV, R(tfn), M(MIR_T_I64, L.sched_ptr, gcpu, 0, 1));
    i2(MIR_MOV, R(tfn), M(MIR_T_I64, L.net_off, tfn, 0, 1));
    BR(MIR_BGE, Lret, R(t), R(tfn));
    // The ifetch translation mutates architectural MMU state: ITLB refills, MMUCR.lrui on every
    // ITLB hit, MMUCR.urc on ITLB miss.
    MIR_label_t Lfast = MIR_new_label(ctx);
    i2(MIR_MOV, R(t), M(MIR_T_U8, D.mmu_on, gcpu, 0, 1));
    BR(MIR_BEQ, Lfast, R(t), I(0));
    i2(MIR_MOV, R(t), M(MIR_T_U8, D.nofast, gcpu, 0, 1));
    BR(MIR_BNE, Lslow, R(t), I(0));
    AP(Lfast);
    MIR_label_t Lvamap = MIR_new_label(ctx);
    MIR_label_t Lleg_miss = vamap_on ? Lvamap : Lslow;
    i2(MIR_MOV, R(cb), M(MIR_T_I64, D.cur_block, gcpu, 0, 1));
    BR(MIR_BEQ, Lslow, R(cb), I(0));
    i2(MIR_MOV, R(pc), M(MIR_T_U32, L.pc, gcpu, 0, 1));
    i3(MIR_AND, R(off), R(pc), I(0x00FF'FFFF));
    auto emit_leg = [&](i64 slot_off, MIR_label_t Lmiss) {
        i2(MIR_MOV, R(s), M(MIR_T_I64, slot_off, cb, 0, 1));
        BR(MIR_BEQ, Lmiss, R(s), I(0));
        i2(MIR_MOV, R(so), M(MIR_T_U32, D.b_start_off, s, 0, 1));
        BR(MIR_BNE, Lmiss, R(so), R(off));
        MIR_label_t Lsliceok2 = MIR_new_label(ctx);
        i2(MIR_MOV, R(bsl), M(MIR_T_U8, D.b_sens, s, 0, 1));
        BR(MIR_BEQ, Lsliceok2, R(bsl), I(0));
        i2(MIR_MOV, R(fpscr), M(MIR_T_U32, D.fpscr, gcpu, 0, 1));
        i3(MIR_URSH, R(slice), R(fpscr), I(19));
        i3(MIR_AND, R(slice), R(slice), I(3));
        i2(MIR_MOV, R(bsl), M(MIR_T_U8, D.b_slice, s, 0, 1));
        BR(MIR_BNE, Lmiss, R(bsl), R(slice));
        AP(Lsliceok2);
        i2(MIR_MOV, R(jva), M(MIR_T_U32, D.b_jit_va, s, 0, 1));
        BR(MIR_BNE, Lmiss, R(jva), R(pc));
        MIR_label_t Lfdok = MIR_new_label(ctx);
        i2(MIR_MOV, R(bsl), M(MIR_T_U8, D.b_has_fpu, s, 0, 1));
        BR(MIR_BEQ, Lfdok, R(bsl), I(0));
        i2(MIR_MOV, R(t), M(MIR_T_U32, D.sr, gcpu, 0, 1));
        i3(MIR_AND, R(t), R(t), I(0x8000));
        BR(MIR_BNE, Lmiss, R(t), I(0));
        AP(Lfdok);
    };
    emit_leg(D.b_link_next, Lleg_miss);
#if SH4_SMC_FLUSH_ONLY
#else
    i2(MIR_MOV, R(bspan), M(MIR_T_U32, D.b_byte_span, s, 0, 1));
    i3(MIR_ADD, R(pend), R(so), R(bspan));
    i3(MIR_SUB, R(pend), R(pend), I(1));
    i3(MIR_URSH, R(pend), R(pend), I(12));
    i3(MIR_URSH, R(p0), R(so), I(12));
    i2(MIR_MOV, R(pv), M(MIR_T_U32, D.page_ver, gcpu, p0, 4));
    i2(MIR_MOV, R(v0), M(MIR_T_U32, D.b_ver0, s, 0, 1));
    BR(MIR_BNE, Lslow, R(pv), R(v0));
    BR(MIR_BEQ, Lhit, R(pend), R(p0));
    i3(MIR_SUB, R(npg), R(pend), R(p0));
    BR(MIR_BGT, Lslow, R(npg), I(1));
    i2(MIR_MOV, R(pv), M(MIR_T_U32, D.page_ver, gcpu, pend, 4));
    i2(MIR_MOV, R(v0), M(MIR_T_U32, D.b_ver0 + 4, s, 0, 1));
    BR(MIR_BNE, Lslow, R(pv), R(v0));
#endif
    AP(Lhit);
#ifdef DC_DIAG_JIT
    i2(MIR_MOV, R(t), M(MIR_T_I64, D.drv_fast, gcpu, 0, 1));
    i3(MIR_ADD, R(t), R(t), I(1));
    i2(MIR_MOV, M(MIR_T_I64, D.drv_fast, gcpu, 0, 1), R(t));
#endif
    i2(MIR_MOV, M(MIR_T_I64, D.cur_block, gcpu, 0, 1), R(s));
    i2(MIR_MOV, R(code), M(MIR_T_I64, D.b_native_fi, s, 0, 1));
    AP(MIR_new_insn(ctx, MIR_JMPI, R(code)));
    if (vamap_on) {
        AP(Lvamap);
        i2(MIR_MOV, R(t), M(MIR_T_U8, D.mmu_on, gcpu, 0, 1));
        BR(MIR_BEQ, Lslow, R(t), I(0));
        i3(MIR_URSH, R(t), R(pc), I(1));
        i3(MIR_AND, R(t), R(t), I(static_cast<i64>(vamap_mask)));
        i3(MIR_LSH, R(so), R(t), I(3));
        i3(MIR_LSH, R(jva), R(t), I(4));
        i3(MIR_ADD, R(so), R(so), R(jva));
        i2(MIR_MOV, R(t), I(reinterpret_cast<i64>(vamap_base)));
        i3(MIR_ADD, R(t), R(t), R(so));
        i2(MIR_MOV, R(s), M(MIR_T_I64, 0, t, 0, 1));
        BR(MIR_BEQ, Lslow, R(s), I(0));
        i2(MIR_MOV, R(so), M(MIR_T_U32, 8, t, 0, 1));
        BR(MIR_BNE, Lslow, R(so), R(pc));
        // P1/P2 (0x8000'0000-0xBFFF'FFFF) is untranslated by architecture: no TLB, no ASID.
        MIR_label_t Lvkey = MIR_new_label(ctx);
        i3(MIR_SUB, R(so), R(pc), I(0x8000'0000ll));
        AP(MIR_new_insn(ctx, MIR_UBLT, MIR_new_label_op(ctx, Lvkey), R(so), I(0x4000'0000ll)));
        i2(MIR_MOV, R(so), M(MIR_T_U32, 12, t, 0, 1));
        i2(MIR_MOV, R(jva), M(MIR_T_U32, D.tlb_epoch, gcpu, 0, 1));
        BR(MIR_BNE, Lslow, R(so), R(jva));
        i2(MIR_MOV, R(so), M(MIR_T_U16, 16, t, 0, 1));
        i2(MIR_MOV, R(jva), M(MIR_T_U32, D.pteh, gcpu, 0, 1));
        i3(MIR_AND, R(jva), R(jva), I(0xFF));
        BR(MIR_BNE, Lslow, R(so), R(jva));
        AP(Lvkey);
        i2(MIR_MOV, R(jva), M(MIR_T_U32, D.b_jit_va, s, 0, 1));
        BR(MIR_BNE, Lslow, R(jva), R(pc));
        i2(MIR_MOV, R(bsl), M(MIR_T_U8, D.b_jit_state, s, 0, 1));
        BR(MIR_BNE, Lslow, R(bsl), I(1));
        i2(MIR_MOV, R(bsl), M(MIR_T_U8, D.b_valid, s, 0, 1));
        BR(MIR_BEQ, Lslow, R(bsl), I(0));
        MIR_label_t Lvs = MIR_new_label(ctx);
        i2(MIR_MOV, R(bsl), M(MIR_T_U8, D.b_sens, s, 0, 1));
        BR(MIR_BEQ, Lvs, R(bsl), I(0));
        i2(MIR_MOV, R(fpscr), M(MIR_T_U32, D.fpscr, gcpu, 0, 1));
        i3(MIR_URSH, R(slice), R(fpscr), I(19));
        i3(MIR_AND, R(slice), R(slice), I(3));
        i2(MIR_MOV, R(bsl), M(MIR_T_U8, D.b_slice, s, 0, 1));
        BR(MIR_BNE, Lslow, R(bsl), R(slice));
        AP(Lvs);
        MIR_label_t Lvf = MIR_new_label(ctx);
        i2(MIR_MOV, R(bsl), M(MIR_T_U8, D.b_has_fpu, s, 0, 1));
        BR(MIR_BEQ, Lvf, R(bsl), I(0));
        i2(MIR_MOV, R(so), M(MIR_T_U32, D.sr, gcpu, 0, 1));
        i3(MIR_AND, R(so), R(so), I(0x8000));
        BR(MIR_BNE, Lslow, R(so), I(0));
        AP(Lvf);
        MIR_label_t Lvcp = MIR_new_label(ctx);
        i2(MIR_MOV, R(bsl), M(MIR_T_U8, D.b_code_prot, s, 0, 1));
        BR(MIR_BNE, Lvcp, R(bsl), I(0));
        i2(MIR_MOV, R(so), M(MIR_T_U32, D.b_verified_gen, s, 0, 1));
        i2(MIR_MOV, R(jva), M(MIR_T_U32, D.ici_gen, gcpu, 0, 1));
        BR(MIR_BNE, Lslow, R(so), R(jva));
        AP(Lvcp);
#ifdef DC_DIAG_JIT
        i2(MIR_MOV, R(t), M(MIR_T_I64, D.vamap_hits, gcpu, 0, 1));
        i3(MIR_ADD, R(t), R(t), I(1));
        i2(MIR_MOV, M(MIR_T_I64, D.vamap_hits, gcpu, 0, 1), R(t));
#endif
        i2(MIR_MOV, M(MIR_T_I64, D.cur_block, gcpu, 0, 1), R(s));
        i2(MIR_MOV, R(code), M(MIR_T_I64, D.b_native_fi, s, 0, 1));
        AP(MIR_new_insn(ctx, MIR_JMPI, R(code)));
    }
    AP(Lslow);
    i2(MIR_MOV, R(tfn), I(reinterpret_cast<i64>(link_resolve)));
    for (u32 i = SH4_JIT_RPIN_NCALLEE; i < npin; i++) i2(MIR_MOV, M(MIR_T_I32, L.r + static_cast<i64>(sh4_rpin_base + i) * 4, gcpu, 0, 1), R(grp[i]));
    AP(MIR_new_call_insn(ctx, 4, MIR_new_ref_op(ctx, plk), R(tfn), R(t), R(gcpu)));
    for (u32 i = SH4_JIT_RPIN_NCALLEE; i < npin; i++) i2(MIR_MOV, R(grp[i]), M(MIR_T_I32, L.r + static_cast<i64>(sh4_rpin_base + i) * 4, gcpu, 0, 1));
    BR(MIR_BEQ, Lret, R(t), I(0));
    AP(MIR_new_insn(ctx, MIR_JMPI, R(t)));
    AP(Lret);
    for (u32 i = 0; i < npin; i++) i2(MIR_MOV, M(MIR_T_I32, L.r + static_cast<i64>(sh4_rpin_base + i) * 4, gcpu, 0, 1), R(grp[i]));
    AP(MIR_new_ret_insn(ctx, 0));
    MIR_finish_func(ctx);
    MIR_finish_module(ctx);
    MIR_load_module(ctx, mod);
    MIR_link(ctx, MIR_set_gen_interface, nullptr);
    return MIR_gen(ctx, fi);
}

#if SH4_EPI_SHARE
inline void *sh4_mir::build_epi_handler(const sh4_mir_layout &L, const sh4_mir_dispatch &D) {
    if (!ctx) init();
    MIR_module_t mod = MIR_new_module(ctx, "sh4epimod");
    MIR_item_t fi = MIR_new_func(ctx, "sh4epish", 0, nullptr, 0);
    MIR_func_t fn = fi->u.func;
    MIR_reg_t gcpu = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "gcpu", SH4_JIT_HR_CPU);
    MIR_reg_t gret = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "gret", SH4_JIT_HR_RET);
    MIR_reg_t gnext = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "gnext", SH4_JIT_HR_NEXT);
    u32 npin = regpin < sh4_rpin_max ? regpin : sh4_rpin_max;
    for (u32 i = 0; i < npin; i++) {
        char rn[8];
        snprintf(rn, sizeof rn, "gR%u", sh4_rpin_base + i);
        MIR_new_global_func_reg(ctx, fn, MIR_T_I64, rn, sh4_rpin_hr[i]);
    }
    auto NR = [&](const char *nm) { return MIR_new_func_reg(ctx, fn, MIR_T_I64, nm); };
    MIR_reg_t t0 = NR("t0"), t1 = NR("t1"), t2 = NR("t2"), pc = NR("pc"), cb = NR("cb");
    auto AP = [&](MIR_insn_t i) { MIR_append_insn(ctx, fi, i); };
    auto R = [&](MIR_reg_t r) { return MIR_new_reg_op(ctx, r); };
    auto I = [&](i64 v) { return MIR_new_int_op(ctx, v); };
    auto M = [&](MIR_type_t ty, i64 disp, MIR_reg_t base) { return MIR_new_mem_op(ctx, ty, disp, base, 0, 1); };
    auto i2 = [&](MIR_insn_code_t c, MIR_op_t a, MIR_op_t b) { AP(MIR_new_insn(ctx, c, a, b)); };
    auto i3 = [&](MIR_insn_code_t c, MIR_op_t a, MIR_op_t b, MIR_op_t d) { AP(MIR_new_insn(ctx, c, a, b, d)); };
    auto BR = [&](MIR_insn_code_t c, MIR_label_t L2, MIR_op_t a, MIR_op_t b) { AP(MIR_new_insn(ctx, c, MIR_new_label_op(ctx, L2), a, b)); };
    MIR_label_t Lout = MIR_new_label(ctx);
    i2(MIR_MOV, R(gnext), R(gret));
    i2(MIR_MOV, R(t0), M(MIR_T_I64, L.mc_ptr, gcpu));
    i2(MIR_MOV, R(t0), M(MIR_T_I64, 0, t0));
    i2(MIR_MOV, R(t1), M(MIR_T_I64, L.sched_ptr, gcpu));
    i2(MIR_MOV, R(t1), M(MIR_T_I64, L.net_off, t1));
    BR(MIR_BGE, Lout, R(t0), R(t1));
    i2(MIR_MOV, R(cb), M(MIR_T_I64, D.cur_block, gcpu));
    BR(MIR_BEQ, Lout, R(cb), I(0));
    i2(MIR_MOV, R(pc), M(MIR_T_U32, L.pc, gcpu));
    auto edge = [&](i32 i, MIR_label_t Lnext) {
        i2(MIR_MOV, R(t1), M(MIR_T_I64, D.b_edge_block + i * 8, cb));
        BR(MIR_BEQ, Lnext, R(t1), I(0));
        i2(MIR_MOV, R(t0), M(MIR_T_U32, D.b_edge_va + i * 4, cb));
        BR(MIR_BNE, Lnext, R(t0), R(pc));
        MIR_label_t Lslok = MIR_new_label(ctx);
        i2(MIR_MOV, R(t0), M(MIR_T_U8, D.b_sens, t1));
        BR(MIR_BEQ, Lslok, R(t0), I(0));
        i2(MIR_MOV, R(t0), M(MIR_T_U32, D.fpscr, gcpu));
        i3(MIR_URSH, R(t0), R(t0), I(19));
        i3(MIR_AND, R(t0), R(t0), I(3));
        i2(MIR_MOV, R(t2), M(MIR_T_U8, D.b_slice, t1));
        BR(MIR_BNE, Lout, R(t2), R(t0));
        AP(Lslok);
        // FD: entering FPU code with SR.FD set must fault.
        MIR_label_t Lfdok = MIR_new_label(ctx);
        i2(MIR_MOV, R(t0), M(MIR_T_U8, D.b_has_fpu, t1));
        BR(MIR_BEQ, Lfdok, R(t0), I(0));
        i2(MIR_MOV, R(t0), M(MIR_T_U32, D.sr, gcpu));
        i3(MIR_AND, R(t0), R(t0), I(0x8000));
        BR(MIR_BEQ, Lfdok, R(t0), I(0));
        i2(MIR_MOV, R(t0), M(MIR_T_U8, D.mmu_on, gcpu));
        BR(MIR_BNE, Lout, R(t0), I(0));
        AP(Lfdok);
        i2(MIR_MOV, M(MIR_T_I64, D.cur_block, gcpu), R(t1));
        i2(MIR_MOV, R(gnext), M(MIR_T_I64, D.b_native_fi, t1));
        AP(MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lout)));
    };
    MIR_label_t Ls1 = MIR_new_label(ctx);
    edge(0, Ls1);
    AP(Ls1);
    edge(1, Lout);
    AP(Lout);
    AP(MIR_new_insn(ctx, MIR_JRET, R(gnext)));
    MIR_finish_func(ctx);
    MIR_finish_module(ctx);
    MIR_load_module(ctx, mod);
    MIR_link(ctx, MIR_set_gen_interface, nullptr);
    return MIR_gen(ctx, fi);
}
#endif

}
