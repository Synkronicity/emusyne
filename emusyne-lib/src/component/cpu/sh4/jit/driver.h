#pragma once
#include "compiler.h"

namespace SH4 {

inline void *sh4_mir::build_driver(const sh4_mir_layout &layout, const sh4_mir_dispatch &dispatch) {
    if (!ctx) init();
    MIR_module_t mod = MIR_new_module(ctx, "sh4drvmod");
    MIR_type_t proto_link_ret_type = MIR_T_P;
    MIR_item_t proto_link = MIR_new_proto(ctx, "sh4drvlk", 1, &proto_link_ret_type, 1, MIR_T_P, "cpu");
    MIR_item_t func_item = MIR_new_func(ctx, "sh4driver", 0, nullptr, 2, MIR_T_P, "cpu", MIR_T_P, "entry");
    MIR_func_t func = func_item->u.func;
    MIR_reg_t cpu_arg = MIR_reg(ctx, "cpu", func);
    MIR_reg_t entry_arg = MIR_reg(ctx, "entry", func);
    MIR_reg_t gcpu = MIR_new_global_func_reg(ctx, func, MIR_T_I64, "gcpu", SH4_JIT_HR_CPU);
    MIR_reg_t gret = MIR_new_global_func_reg(ctx, func, MIR_T_I64, "gret", SH4_JIT_HR_RET);
    u32 npin = regpin < sh4_rpin_max ? regpin : sh4_rpin_max;
    MIR_reg_t pinned_regs[SH4_JIT_REGPIN_MAX + 1];
    for (u32 i = 0; i < npin; i++) {
        char reg_name[8];
        snprintf(reg_name, sizeof reg_name, "gR%u", sh4_rpin_base + i);
        pinned_regs[i] = MIR_new_global_func_reg(ctx, func, MIR_T_I64, reg_name, sh4_rpin_hr[i]);
    }
    MIR_reg_t tmp = MIR_new_func_reg(ctx, func, MIR_T_I64, "t"), tfn = MIR_new_func_reg(ctx, func, MIR_T_I64, "tfn");
    auto new_reg = [&](const char *name) { return MIR_new_func_reg(ctx, func, MIR_T_I64, name); };
    MIR_reg_t prev_block = new_reg("cb"), next_block = new_reg("s"), pc = new_reg("pc"), off = new_reg("off"), start_off = new_reg("so"), fpscr = new_reg("fpscr"),
              slice = new_reg("slice"), block_flag = new_reg("bsl"), jit_va = new_reg("jva"), code = new_reg("code");
#if !SH4_SMC_FLUSH_ONLY
    MIR_reg_t byte_span = new_reg("bspan"), last_page = new_reg("pend"), first_page = new_reg("p0"), extra_pages = new_reg("npg"), page_ver = new_reg("pv"), block_ver = new_reg("v0");
#endif
    MIR_label_t Lloop = MIR_new_label(ctx), Lslow = MIR_new_label(ctx), Lhit = MIR_new_label(ctx), Lret = MIR_new_label(ctx);
    auto append = [&](MIR_insn_t insn) { MIR_append_insn(ctx, func_item, insn); };
    auto reg_op = [&](MIR_reg_t reg) { return MIR_new_reg_op(ctx, reg); };
    auto int_op = [&](i64 value) { return MIR_new_int_op(ctx, value); };
    auto mem_op = [&](MIR_type_t type, i64 disp, MIR_reg_t base, MIR_reg_t idx, i32 scale) { return MIR_new_mem_op(ctx, type, disp, base, idx, scale); };
    auto emit2 = [&](MIR_insn_code_t insn_code, MIR_op_t dst, MIR_op_t src) { append(MIR_new_insn(ctx, insn_code, dst, src)); };
    auto emit3 = [&](MIR_insn_code_t insn_code, MIR_op_t dst, MIR_op_t src1, MIR_op_t src2) { append(MIR_new_insn(ctx, insn_code, dst, src1, src2)); };
    auto branch = [&](MIR_insn_code_t insn_code, MIR_label_t target, MIR_op_t lhs, MIR_op_t rhs) { append(MIR_new_insn(ctx, insn_code, MIR_new_label_op(ctx, target), lhs, rhs)); };
    emit2(MIR_MOV, reg_op(gcpu), reg_op(cpu_arg));
    for (u32 i = 0; i < npin; i++) emit2(MIR_MOV, reg_op(pinned_regs[i]), mem_op(MIR_T_I32, layout.r + static_cast<i64>(sh4_rpin_base + i) * 4, gcpu, 0, 1));
    emit2(MIR_LADDR, reg_op(tmp), MIR_new_label_op(ctx, Lloop));
    emit2(MIR_MOV, reg_op(gret), reg_op(tmp));
    append(MIR_new_insn(ctx, MIR_JMPI, reg_op(entry_arg)));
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
    emit2(MIR_MOV, reg_op(prev_block), mem_op(MIR_T_I64, dispatch.cur_block, gcpu, 0, 1));
    branch(MIR_BEQ, Lslow, reg_op(prev_block), int_op(0));
    emit2(MIR_MOV, reg_op(pc), mem_op(MIR_T_U32, layout.pc, gcpu, 0, 1));
    emit3(MIR_AND, reg_op(off), reg_op(pc), int_op(0x00FF'FFFF));
    auto emit_leg = [&](i64 slot_off, MIR_label_t Lmiss) {
        emit2(MIR_MOV, reg_op(next_block), mem_op(MIR_T_I64, slot_off, prev_block, 0, 1));
        branch(MIR_BEQ, Lmiss, reg_op(next_block), int_op(0));
        emit2(MIR_MOV, reg_op(start_off), mem_op(MIR_T_U32, dispatch.b_start_off, next_block, 0, 1));
        branch(MIR_BNE, Lmiss, reg_op(start_off), reg_op(off));
        MIR_label_t Lslice_ok = MIR_new_label(ctx);
        emit2(MIR_MOV, reg_op(block_flag), mem_op(MIR_T_U8, dispatch.b_sens, next_block, 0, 1));
        branch(MIR_BEQ, Lslice_ok, reg_op(block_flag), int_op(0));
        emit2(MIR_MOV, reg_op(fpscr), mem_op(MIR_T_U32, dispatch.fpscr, gcpu, 0, 1));
        emit3(MIR_URSH, reg_op(slice), reg_op(fpscr), int_op(19));
        emit3(MIR_AND, reg_op(slice), reg_op(slice), int_op(3));
        emit2(MIR_MOV, reg_op(block_flag), mem_op(MIR_T_U8, dispatch.b_slice, next_block, 0, 1));
        branch(MIR_BNE, Lmiss, reg_op(block_flag), reg_op(slice));
        append(Lslice_ok);
        emit2(MIR_MOV, reg_op(jit_va), mem_op(MIR_T_U32, dispatch.b_jit_va, next_block, 0, 1));
        branch(MIR_BNE, Lmiss, reg_op(jit_va), reg_op(pc));
        MIR_label_t Lfd_ok = MIR_new_label(ctx);
        emit2(MIR_MOV, reg_op(block_flag), mem_op(MIR_T_U8, dispatch.b_has_fpu, next_block, 0, 1));
        branch(MIR_BEQ, Lfd_ok, reg_op(block_flag), int_op(0));
        emit2(MIR_MOV, reg_op(tmp), mem_op(MIR_T_U32, dispatch.sr, gcpu, 0, 1));
        emit3(MIR_AND, reg_op(tmp), reg_op(tmp), int_op(0x8000));
        branch(MIR_BNE, Lmiss, reg_op(tmp), int_op(0));
        append(Lfd_ok);
    };
    emit_leg(dispatch.b_link_next, Lleg_miss);
#if SH4_SMC_FLUSH_ONLY
#else
    emit2(MIR_MOV, reg_op(byte_span), mem_op(MIR_T_U32, dispatch.b_byte_span, next_block, 0, 1));
    emit3(MIR_ADD, reg_op(last_page), reg_op(start_off), reg_op(byte_span));
    emit3(MIR_SUB, reg_op(last_page), reg_op(last_page), int_op(1));
    emit3(MIR_URSH, reg_op(last_page), reg_op(last_page), int_op(12));
    emit3(MIR_URSH, reg_op(first_page), reg_op(start_off), int_op(12));
    emit2(MIR_MOV, reg_op(page_ver), mem_op(MIR_T_U32, dispatch.page_ver, gcpu, first_page, 4));
    emit2(MIR_MOV, reg_op(block_ver), mem_op(MIR_T_U32, dispatch.b_ver0, next_block, 0, 1));
    branch(MIR_BNE, Lslow, reg_op(page_ver), reg_op(block_ver));
    branch(MIR_BEQ, Lhit, reg_op(last_page), reg_op(first_page));
    emit3(MIR_SUB, reg_op(extra_pages), reg_op(last_page), reg_op(first_page));
    branch(MIR_BGT, Lslow, reg_op(extra_pages), int_op(1));
    emit2(MIR_MOV, reg_op(page_ver), mem_op(MIR_T_U32, dispatch.page_ver, gcpu, last_page, 4));
    emit2(MIR_MOV, reg_op(block_ver), mem_op(MIR_T_U32, dispatch.b_ver0 + 4, next_block, 0, 1));
    branch(MIR_BNE, Lslow, reg_op(page_ver), reg_op(block_ver));
#endif
    append(Lhit);
#ifdef DC_DIAG_JIT
    emit2(MIR_MOV, reg_op(tmp), mem_op(MIR_T_I64, dispatch.drv_fast, gcpu, 0, 1));
    emit3(MIR_ADD, reg_op(tmp), reg_op(tmp), int_op(1));
    emit2(MIR_MOV, mem_op(MIR_T_I64, dispatch.drv_fast, gcpu, 0, 1), reg_op(tmp));
#endif
    emit2(MIR_MOV, mem_op(MIR_T_I64, dispatch.cur_block, gcpu, 0, 1), reg_op(next_block));
    emit2(MIR_MOV, reg_op(code), mem_op(MIR_T_I64, dispatch.b_native_fi, next_block, 0, 1));
    append(MIR_new_insn(ctx, MIR_JMPI, reg_op(code)));
    if (vamap_on) {
        append(Lvamap);
        emit2(MIR_MOV, reg_op(tmp), mem_op(MIR_T_U8, dispatch.mmu_on, gcpu, 0, 1));
        branch(MIR_BEQ, Lslow, reg_op(tmp), int_op(0));
        emit3(MIR_URSH, reg_op(tmp), reg_op(pc), int_op(1));
        emit3(MIR_AND, reg_op(tmp), reg_op(tmp), int_op(static_cast<i64>(vamap_mask)));
        emit3(MIR_LSH, reg_op(start_off), reg_op(tmp), int_op(3));
        emit3(MIR_LSH, reg_op(jit_va), reg_op(tmp), int_op(4));
        emit3(MIR_ADD, reg_op(start_off), reg_op(start_off), reg_op(jit_va));
        emit2(MIR_MOV, reg_op(tmp), int_op(reinterpret_cast<i64>(vamap_base)));
        emit3(MIR_ADD, reg_op(tmp), reg_op(tmp), reg_op(start_off));
        emit2(MIR_MOV, reg_op(next_block), mem_op(MIR_T_I64, 0, tmp, 0, 1));
        branch(MIR_BEQ, Lslow, reg_op(next_block), int_op(0));
        emit2(MIR_MOV, reg_op(start_off), mem_op(MIR_T_U32, 8, tmp, 0, 1));
        branch(MIR_BNE, Lslow, reg_op(start_off), reg_op(pc));
        // P1/P2 (0x8000'0000-0xBFFF'FFFF) is untranslated by architecture: no TLB, no ASID.
        MIR_label_t Lvamap_key_ok = MIR_new_label(ctx);
        emit3(MIR_SUB, reg_op(start_off), reg_op(pc), int_op(0x8000'0000ll));
        append(MIR_new_insn(ctx, MIR_UBLT, MIR_new_label_op(ctx, Lvamap_key_ok), reg_op(start_off), int_op(0x4000'0000ll)));
        emit2(MIR_MOV, reg_op(start_off), mem_op(MIR_T_U32, 12, tmp, 0, 1));
        emit2(MIR_MOV, reg_op(jit_va), mem_op(MIR_T_U32, dispatch.tlb_epoch, gcpu, 0, 1));
        branch(MIR_BNE, Lslow, reg_op(start_off), reg_op(jit_va));
        emit2(MIR_MOV, reg_op(start_off), mem_op(MIR_T_U16, 16, tmp, 0, 1));
        emit2(MIR_MOV, reg_op(jit_va), mem_op(MIR_T_U32, dispatch.pteh, gcpu, 0, 1));
        emit3(MIR_AND, reg_op(jit_va), reg_op(jit_va), int_op(0xFF));
        branch(MIR_BNE, Lslow, reg_op(start_off), reg_op(jit_va));
        append(Lvamap_key_ok);
        emit2(MIR_MOV, reg_op(jit_va), mem_op(MIR_T_U32, dispatch.b_jit_va, next_block, 0, 1));
        branch(MIR_BNE, Lslow, reg_op(jit_va), reg_op(pc));
        emit2(MIR_MOV, reg_op(block_flag), mem_op(MIR_T_U8, dispatch.b_jit_state, next_block, 0, 1));
        branch(MIR_BNE, Lslow, reg_op(block_flag), int_op(1));
        emit2(MIR_MOV, reg_op(block_flag), mem_op(MIR_T_U8, dispatch.b_valid, next_block, 0, 1));
        branch(MIR_BEQ, Lslow, reg_op(block_flag), int_op(0));
        MIR_label_t Lvamap_slice_ok = MIR_new_label(ctx);
        emit2(MIR_MOV, reg_op(block_flag), mem_op(MIR_T_U8, dispatch.b_sens, next_block, 0, 1));
        branch(MIR_BEQ, Lvamap_slice_ok, reg_op(block_flag), int_op(0));
        emit2(MIR_MOV, reg_op(fpscr), mem_op(MIR_T_U32, dispatch.fpscr, gcpu, 0, 1));
        emit3(MIR_URSH, reg_op(slice), reg_op(fpscr), int_op(19));
        emit3(MIR_AND, reg_op(slice), reg_op(slice), int_op(3));
        emit2(MIR_MOV, reg_op(block_flag), mem_op(MIR_T_U8, dispatch.b_slice, next_block, 0, 1));
        branch(MIR_BNE, Lslow, reg_op(block_flag), reg_op(slice));
        append(Lvamap_slice_ok);
        MIR_label_t Lvamap_fd_ok = MIR_new_label(ctx);
        emit2(MIR_MOV, reg_op(block_flag), mem_op(MIR_T_U8, dispatch.b_has_fpu, next_block, 0, 1));
        branch(MIR_BEQ, Lvamap_fd_ok, reg_op(block_flag), int_op(0));
        emit2(MIR_MOV, reg_op(start_off), mem_op(MIR_T_U32, dispatch.sr, gcpu, 0, 1));
        emit3(MIR_AND, reg_op(start_off), reg_op(start_off), int_op(0x8000));
        branch(MIR_BNE, Lslow, reg_op(start_off), int_op(0));
        append(Lvamap_fd_ok);
        MIR_label_t Lvamap_code_ok = MIR_new_label(ctx);
        emit2(MIR_MOV, reg_op(block_flag), mem_op(MIR_T_U8, dispatch.b_code_prot, next_block, 0, 1));
        branch(MIR_BNE, Lvamap_code_ok, reg_op(block_flag), int_op(0));
        emit2(MIR_MOV, reg_op(start_off), mem_op(MIR_T_U32, dispatch.b_verified_gen, next_block, 0, 1));
        emit2(MIR_MOV, reg_op(jit_va), mem_op(MIR_T_U32, dispatch.ici_gen, gcpu, 0, 1));
        branch(MIR_BNE, Lslow, reg_op(start_off), reg_op(jit_va));
        append(Lvamap_code_ok);
#ifdef DC_DIAG_JIT
        emit2(MIR_MOV, reg_op(tmp), mem_op(MIR_T_I64, dispatch.vamap_hits, gcpu, 0, 1));
        emit3(MIR_ADD, reg_op(tmp), reg_op(tmp), int_op(1));
        emit2(MIR_MOV, mem_op(MIR_T_I64, dispatch.vamap_hits, gcpu, 0, 1), reg_op(tmp));
#endif
        emit2(MIR_MOV, mem_op(MIR_T_I64, dispatch.cur_block, gcpu, 0, 1), reg_op(next_block));
        emit2(MIR_MOV, reg_op(code), mem_op(MIR_T_I64, dispatch.b_native_fi, next_block, 0, 1));
        append(MIR_new_insn(ctx, MIR_JMPI, reg_op(code)));
    }
    append(Lslow);
    emit2(MIR_MOV, reg_op(tfn), int_op(reinterpret_cast<i64>(link_resolve)));
    for (u32 i = SH4_JIT_RPIN_NCALLEE; i < npin; i++) emit2(MIR_MOV, mem_op(MIR_T_I32, layout.r + static_cast<i64>(sh4_rpin_base + i) * 4, gcpu, 0, 1), reg_op(pinned_regs[i]));
    append(MIR_new_call_insn(ctx, 4, MIR_new_ref_op(ctx, proto_link), reg_op(tfn), reg_op(tmp), reg_op(gcpu)));
    for (u32 i = SH4_JIT_RPIN_NCALLEE; i < npin; i++) emit2(MIR_MOV, reg_op(pinned_regs[i]), mem_op(MIR_T_I32, layout.r + static_cast<i64>(sh4_rpin_base + i) * 4, gcpu, 0, 1));
    branch(MIR_BEQ, Lret, reg_op(tmp), int_op(0));
    append(MIR_new_insn(ctx, MIR_JMPI, reg_op(tmp)));
    append(Lret);
    for (u32 i = 0; i < npin; i++) emit2(MIR_MOV, mem_op(MIR_T_I32, layout.r + static_cast<i64>(sh4_rpin_base + i) * 4, gcpu, 0, 1), reg_op(pinned_regs[i]));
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
        char reg_name[8];
        snprintf(reg_name, sizeof reg_name, "gR%u", sh4_rpin_base + i);
        MIR_new_global_func_reg(ctx, func, MIR_T_I64, reg_name, sh4_rpin_hr[i]);
    }
    auto new_reg = [&](const char *name) { return MIR_new_func_reg(ctx, func, MIR_T_I64, name); };
    MIR_reg_t tmp0 = new_reg("t0"), tmp1 = new_reg("t1"), tmp2 = new_reg("t2"), pc = new_reg("pc"), prev_block = new_reg("cb");
    auto append = [&](MIR_insn_t insn) { MIR_append_insn(ctx, func_item, insn); };
    auto reg_op = [&](MIR_reg_t reg) { return MIR_new_reg_op(ctx, reg); };
    auto int_op = [&](i64 value) { return MIR_new_int_op(ctx, value); };
    auto mem_op = [&](MIR_type_t type, i64 disp, MIR_reg_t base) { return MIR_new_mem_op(ctx, type, disp, base, 0, 1); };
    auto emit2 = [&](MIR_insn_code_t insn_code, MIR_op_t dst, MIR_op_t src) { append(MIR_new_insn(ctx, insn_code, dst, src)); };
    auto emit3 = [&](MIR_insn_code_t insn_code, MIR_op_t dst, MIR_op_t src1, MIR_op_t src2) { append(MIR_new_insn(ctx, insn_code, dst, src1, src2)); };
    auto branch = [&](MIR_insn_code_t insn_code, MIR_label_t target, MIR_op_t lhs, MIR_op_t rhs) { append(MIR_new_insn(ctx, insn_code, MIR_new_label_op(ctx, target), lhs, rhs)); };
    MIR_label_t Lout = MIR_new_label(ctx);
    emit2(MIR_MOV, reg_op(gnext), reg_op(gret));
    emit2(MIR_MOV, reg_op(tmp0), mem_op(MIR_T_I64, layout.mc_ptr, gcpu));
    emit2(MIR_MOV, reg_op(tmp0), mem_op(MIR_T_I64, 0, tmp0));
    emit2(MIR_MOV, reg_op(tmp1), mem_op(MIR_T_I64, layout.sched_ptr, gcpu));
    emit2(MIR_MOV, reg_op(tmp1), mem_op(MIR_T_I64, layout.net_off, tmp1));
    branch(MIR_BGE, Lout, reg_op(tmp0), reg_op(tmp1));
    emit2(MIR_MOV, reg_op(prev_block), mem_op(MIR_T_I64, dispatch.cur_block, gcpu));
    branch(MIR_BEQ, Lout, reg_op(prev_block), int_op(0));
    emit2(MIR_MOV, reg_op(pc), mem_op(MIR_T_U32, layout.pc, gcpu));
    auto edge = [&](i32 edge_index, MIR_label_t Lnext) {
        emit2(MIR_MOV, reg_op(tmp1), mem_op(MIR_T_I64, dispatch.b_edge_block + edge_index * 8, prev_block));
        branch(MIR_BEQ, Lnext, reg_op(tmp1), int_op(0));
        emit2(MIR_MOV, reg_op(tmp0), mem_op(MIR_T_U32, dispatch.b_edge_va + edge_index * 4, prev_block));
        branch(MIR_BNE, Lnext, reg_op(tmp0), reg_op(pc));
        MIR_label_t Lslice_ok = MIR_new_label(ctx);
        emit2(MIR_MOV, reg_op(tmp0), mem_op(MIR_T_U8, dispatch.b_sens, tmp1));
        branch(MIR_BEQ, Lslice_ok, reg_op(tmp0), int_op(0));
        emit2(MIR_MOV, reg_op(tmp0), mem_op(MIR_T_U32, dispatch.fpscr, gcpu));
        emit3(MIR_URSH, reg_op(tmp0), reg_op(tmp0), int_op(19));
        emit3(MIR_AND, reg_op(tmp0), reg_op(tmp0), int_op(3));
        emit2(MIR_MOV, reg_op(tmp2), mem_op(MIR_T_U8, dispatch.b_slice, tmp1));
        branch(MIR_BNE, Lout, reg_op(tmp2), reg_op(tmp0));
        append(Lslice_ok);
        // FD: entering FPU code with SR.FD set must fault.
        MIR_label_t Lfd_ok = MIR_new_label(ctx);
        emit2(MIR_MOV, reg_op(tmp0), mem_op(MIR_T_U8, dispatch.b_has_fpu, tmp1));
        branch(MIR_BEQ, Lfd_ok, reg_op(tmp0), int_op(0));
        emit2(MIR_MOV, reg_op(tmp0), mem_op(MIR_T_U32, dispatch.sr, gcpu));
        emit3(MIR_AND, reg_op(tmp0), reg_op(tmp0), int_op(0x8000));
        branch(MIR_BEQ, Lfd_ok, reg_op(tmp0), int_op(0));
        emit2(MIR_MOV, reg_op(tmp0), mem_op(MIR_T_U8, dispatch.mmu_on, gcpu));
        branch(MIR_BNE, Lout, reg_op(tmp0), int_op(0));
        append(Lfd_ok);
        emit2(MIR_MOV, mem_op(MIR_T_I64, dispatch.cur_block, gcpu), reg_op(tmp1));
        emit2(MIR_MOV, reg_op(gnext), mem_op(MIR_T_I64, dispatch.b_native_fi, tmp1));
        append(MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lout)));
    };
    MIR_label_t Ltry_edge1 = MIR_new_label(ctx);
    edge(0, Ltry_edge1);
    append(Ltry_edge1);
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
