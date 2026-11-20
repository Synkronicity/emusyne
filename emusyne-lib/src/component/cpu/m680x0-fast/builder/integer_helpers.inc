template<M68x_kinds cpukind>
static void build_bitfield_mem_seqs(core<cpukind> &cpu)
{
    // Always-32-bit-plus-conditional-byte read (BFTST/BFEXTU/BFEXTS/BFFFO).
    cpu.SEQ_BITFIELD_READLONG = push_uop(cpu, UOP_BITFIELD_RD_SETUP, 4, 0);
    push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_HI);
    // NOT the generic UOP_RD_LO here -- its FC is a build-time-fixed u.a, but this SAME shared
    // entry point services both data-space (An-indirect etc) and program-space (d16(PC)/
    // d8(PC,Xn), read-only ops only) callers, so the low word's FC must use the RUNTIME
    // bf_program_read check UOP_BITFIELD_RD_SETUP already does (corpus-verified mismatch:
    // m68020 chunk_49920.bin idx35, BFTST (d16,PC) -- only the long read's 2nd word had the
    // wrong FC, the 1st word/everything else was already correct).
    push_uop(cpu, UOP_BITFIELD_RD_SETUP, 2, 2);
    push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_LO);
    push_uop(cpu, UOP_BITFIELD_RL_MAYBE_BYTE);
    push_uop(cpu, UOP_BITFIELD_RD_SETUP, 1, 4);
    push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3, 1);
    push_uop(cpu, UOP_BITFIELD_RL_STASH_BYTE);
    cpu.SEQ_BITFIELD_RL_COMPUTE = push_uop(cpu, UOP_BITFIELD_RL_COMPUTE);
    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
    push_uop(cpu, UOP_PF0);
    push_pf_tail_no_write(cpu);

    // bcount1: single byte.
    cpu.SEQ_BITFIELD_RD[0] = push_uop(cpu, UOP_BITFIELD_RD_SETUP, 1, 0);
    push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3, 1);
    push_uop(cpu, UOP_BITFIELD_ASSEMBLE1);

    // bcount2: single word.
    cpu.SEQ_BITFIELD_RD[1] = push_uop(cpu, UOP_BITFIELD_RD_SETUP, 2, 0);
    push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3, 2);
    push_uop(cpu, UOP_BITFIELD_ASSEMBLE2);

    // bcount3: word, then byte at +2.
    cpu.SEQ_BITFIELD_RD[2] = push_uop(cpu, UOP_BITFIELD_RD_SETUP, 2, 0);
    push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3, 2);
    push_uop(cpu, UOP_BITFIELD_ASSEMBLE3_STASH);
    push_uop(cpu, UOP_BITFIELD_RD_SETUP, 1, 2);
    push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3, 1);
    push_uop(cpu, UOP_BITFIELD_ASSEMBLE3_FINAL);

    // bcount4: single long.
    cpu.SEQ_BITFIELD_RD[3] = push_uop(cpu, UOP_BITFIELD_RD_SETUP, 4, 0);
    push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_HI);
    push_uop(cpu, UOP_RD_LO); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_LO);
    push_uop(cpu, UOP_BITFIELD_ASSEMBLE4);

    // bcount5: long, then byte at +4.
    cpu.SEQ_BITFIELD_RD[4] = push_uop(cpu, UOP_BITFIELD_RD_SETUP, 4, 0);
    push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_HI);
    push_uop(cpu, UOP_RD_LO); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_LO);
    push_uop(cpu, UOP_BITFIELD_ASSEMBLE5_STASH);
    push_uop(cpu, UOP_BITFIELD_RD_SETUP, 1, 4);
    push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3, 1);
    push_uop(cpu, UOP_BITFIELD_ASSEMBLE5_FINAL);

    cpu.SEQ_BITFIELD_RW_COMPUTE = push_uop(cpu, UOP_BITFIELD_RW_COMPUTE);

    // bcount1: single byte write.
    cpu.SEQ_BITFIELD_WR[0] = push_uop(cpu, UOP_BITFIELD_WR_SETUP, 1, 0, 0);
    push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
    push_uop(cpu, UOP_PF0);
    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
    push_uop(cpu, UOP_PF0);
    push_pf_tail_no_write(cpu);

    // bcount2: single word write.
    cpu.SEQ_BITFIELD_WR[1] = push_uop(cpu, UOP_BITFIELD_WR_SETUP, 2, 0, 0);
    push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
    push_uop(cpu, UOP_PF0);
    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
    push_uop(cpu, UOP_PF0);
    push_pf_tail_no_write(cpu);

    // bcount3: word at +0, then byte at +2.
    cpu.SEQ_BITFIELD_WR[2] = push_uop(cpu, UOP_BITFIELD_WR_SETUP, 2, 0, 0);
    push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
    push_uop(cpu, UOP_BITFIELD_WR_SETUP, 1, 2, 1);
    push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
    push_uop(cpu, UOP_PF0);
    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
    push_uop(cpu, UOP_PF0);
    push_pf_tail_no_write(cpu);

    // bcount4: long write, hi word at +0 then lo word at +2.
    cpu.SEQ_BITFIELD_WR[3] = push_uop(cpu, UOP_BITFIELD_WR_SETUP, 2, 0, 0);
    push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
    push_uop(cpu, UOP_BITFIELD_WR_SETUP, 2, 2, 1);
    push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
    push_uop(cpu, UOP_PF0);
    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
    push_uop(cpu, UOP_PF0);
    push_pf_tail_no_write(cpu);

    // bcount5: long hi/lo, then byte at +4.
    cpu.SEQ_BITFIELD_WR[4] = push_uop(cpu, UOP_BITFIELD_WR_SETUP, 2, 0, 0);
    push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
    push_uop(cpu, UOP_BITFIELD_WR_SETUP, 2, 2, 1);
    push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
    push_uop(cpu, UOP_BITFIELD_WR_SETUP, 1, 4, 2);
    push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
    push_uop(cpu, UOP_PF0);
    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
    push_uop(cpu, UOP_PF0);
    push_pf_tail_no_write(cpu);
}

// MOVE predecrement-dest case writes immediately after the source read with no intervening
// prefetch fetch.
template<M68x_kinds cpukind>
static void push_rmw_tail(core<cpukind> &cpu, u8 sz, bool skip_leading_shift = false, bool extra_refill = false)
{
    if (!skip_leading_shift) { push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT); }
    if (sz == 4) {
        push_uop(cpu, UOP_WR_RMW_LO); push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
        push_uop(cpu, UOP_WR_RMW_HI); push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2);
        if (extra_refill) {
            push_uop(cpu, UOP_WR3);
            push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, UOP_PF0); push_pf_tail_no_write(cpu);
        } else push_uop(cpu, UOP_WR3_END);
    } else {
        push_uop(cpu, UOP_WR_RMW, sz); push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2);
        if (extra_refill) {
            push_uop(cpu, UOP_WR3);
            push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, UOP_PF0); push_pf_tail_no_write(cpu);
        } else push_uop(cpu, UOP_WR3_END);
    }
}

// 68010+ CLR is write-only. A real 68010 CLR whose single write faults leaves ZERO bus activity
// and ZERO CCR change: its pushed SR still has the ORIGINAL Z bit, not CLR's own Z=1. MOVE FROM
// CCR/MOVE FROM SR, 68010+, are exactly this shape: written but never read first.
template<M68x_kinds cpukind>
static u16 build_write_only_seq(core<cpukind> &cpu, M68x::address_modes k0, u8 sz,
                                 uop_op final_op, u8 final_a, u8 final_b)
{
    u16 seq;
    if (is_indirect_family(k0)) {
        seq = push_uop(cpu, UOP_CLR_EA_SETUP, sz);
        if (k0 == M68x::AM_address_register_indirect_with_predecrement) {
            push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT);
        }
        push_uop(cpu, UOP_CLR_FAULT_CHECK, sz, 0);
        push_uop(cpu, final_op, final_a, final_b);
        push_rmw_tail(cpu, sz);
    } else if (k0 == M68x::AM_absolute_long_data) {
        seq = push_uop(cpu, UOP_EA_ABSL, 0, 0);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3);
        push_uop(cpu, UOP_EA_ABSL_LO, 1, sz);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_ABSL_END);
        push_uop(cpu, UOP_CLR_FAULT_CHECK, sz, 2);
        push_uop(cpu, final_op, final_a, final_b);
        push_rmw_tail(cpu, sz);
    } else {
        const bool index_penalty = (k0 == M68x::AM_address_register_indirect_with_index);
        seq = push_uop(cpu, UOP_EA_EXT1, 0x02, 0, sz);
        if (index_penalty) { push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT); }
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_CLR_FAULT_CHECK, sz, 1);
        push_uop(cpu, final_op, final_a, final_b);
        push_rmw_tail(cpu, sz);
    }
    return seq;
}

template<M68x_kinds cpukind>
static u16 build_clr_write_only_seq(core<cpukind> &cpu, M68x::address_modes k0, u8 sz)
{
    return build_write_only_seq(cpu, k0, sz, UOP_UNARY_M, UNA_CLR, 0);
}

template<M68x_kinds cpukind>
static void push_move_write_tail(core<cpukind> &cpu, u8 sz, bool extra_refill = false)
{
    push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
    if (sz == 4) { push_uop(cpu, UOP_WR_LO); push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3); }
    if (extra_refill) { push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT); }
    push_uop(cpu, UOP_PF0); push_pf_tail_no_write(cpu);
}
static bool move_dst_ok(M68x::address_modes k)
{
    return k == M68x::AM_address_register_indirect
        || k == M68x::AM_address_register_indirect_with_postincrement;
}

template<M68x_kinds cpukind>
static u16 compile_ea_insn(core<cpukind> &cpu, bool is_move, alu_op op, bool write_back,
                           u8 omode, M68x::address_modes k0, M68x::address_modes k1, u8 sz)
{
    const bool d0 = k0 == M68x::AM_data_register_direct;
    const bool d1 = k1 == M68x::AM_data_register_direct;
    const bool src_read_ok = is_indirect_family(k0) || is_ext1_family(k0)
                           || is_pcrel_family(k0) || k0 == M68x::AM_absolute_long_data;

    if (is_move) {
        switch (omode) {
            case M68x::OM_r_r:
                if (!d1 || !(d0 || k0 == M68x::AM_address_register_direct)) return NO_SEQ;
                { u16 s = push_uop(cpu, UOP_MOVE_DR_DR, 0, ASRC_DR); push_pf_tail_write_dr(cpu); return s; }
            case M68x::OM_ea_r:
                if (!d1) return NO_SEQ;
                if (k0 == M68x::AM_immediate) {
                    u16 s;
                    if (sz == 4) {
                        s = push_uop(cpu, UOP_FETCH_IMM_HI);
                        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                        push_uop(cpu, UOP_FETCH_IMM_LO);
                        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                    } else {
                        s = push_uop(cpu, UOP_FETCH_IMM);
                        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                    }
                    push_uop(cpu, UOP_MOVE_DR_DR, 0, ASRC_MEM); push_pf_tail_write_dr(cpu);
                    return s;
                }
                if (!src_read_ok) return NO_SEQ;
                { u16 s = emit_ea_read(cpu, k0, sz, 0); push_uop(cpu, UOP_MOVE_DR_DR, 0, ASRC_MEM); push_pf_tail_write_dr(cpu); return s; }
            case M68x::OM_r_ea:
                if (!(d0 || k0 == M68x::AM_address_register_direct)) return NO_SEQ;
                if (k1 == M68x::AM_address_register_indirect_with_predecrement) {
                    u16 s = push_uop(cpu, UOP_MOVE_PREDEC_SETUP, sz);
                    push_rmw_tail(cpu, sz);
                    return s;
                }
                if (move_dst_ok(k1))
                    { u16 s = push_uop(cpu, UOP_MOVE_M_SETUP, sz, ASRC_DR); push_move_write_tail(cpu, sz); return s; }
                if (is_ext1_family(k1))
                    return push_move_write_ext1(cpu, sz, 1, k1 == M68x::AM_address_register_indirect_with_index);
                if (k1 == M68x::AM_absolute_long_data)
                    return push_move_write_absl(cpu, sz, 1);
                return NO_SEQ;
            case M68x::OM_ea_ea:
                if (!(src_read_ok || k0 == M68x::AM_immediate)) return NO_SEQ;
                {
                    u16 s;
                    if (k0 == M68x::AM_immediate) {
                        if (sz == 4) {
                            s = push_uop(cpu, UOP_FETCH_IMM_HI);
                            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                            push_uop(cpu, UOP_FETCH_IMM_LO);
                            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                        } else {
                            s = push_uop(cpu, UOP_FETCH_IMM);
                            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                        }
                    }
                    // 68000 fetches the DEST's own extension word BEFORE the source data read
                    // for ea_ea, opposite of 68010+, which read source data first.
                    bool dest_needs_ext_fetch = false;
                    bool using_deferred_read = false;
                    bool src_ext1_shift_deferred = false;
                    if (k0 != M68x::AM_immediate) {
                        if constexpr (cpukind >= M68K_M68010) {
                            dest_needs_ext_fetch = is_ext1_family(k1) || k1 == M68x::AM_absolute_long_data;
                            using_deferred_read = is_ext1_family(k0) || is_pcrel_family(k0);
                            src_ext1_shift_deferred = using_deferred_read && dest_needs_ext_fetch;
                            s = emit_ea_ea_src_read(cpu, k0, sz, dest_needs_ext_fetch);
                        } else {
                            s = emit_ea_read(cpu, k0, sz, 0);
                        }
                    }
                    // ext1-family k0, 68010+, dest needing no extension word of its own:
                    // [src read][write][refill][refill], nothing between read/write.
                    const bool owed_refill = using_deferred_read && !dest_needs_ext_fetch;
                    if (move_dst_ok(k1)) {
                        push_uop(cpu, UOP_MOVE_M_SETUP, sz, ASRC_MEM); push_move_write_tail(cpu, sz, owed_refill);
                    } else if (k1 == M68x::AM_address_register_indirect_with_predecrement) {
                        push_uop(cpu, UOP_MOVE_PREDEC_SETUP, sz, ASRC_MEM); push_rmw_tail(cpu, sz, owed_refill, owed_refill);
                    } else if (is_ext1_family(k1)) {
                        push_move_write_ext1(cpu, sz, 1, k1 == M68x::AM_address_register_indirect_with_index, ASRC_MEM, src_ext1_shift_deferred);
                    } else if (k1 == M68x::AM_absolute_long_data) {
                        if (k0 == M68x::AM_immediate) push_move_write_absl(cpu, sz, 1, ASRC_MEM);
                        else push_move_write_absl_mem(cpu, sz);
                    } else return NO_SEQ;
                    return s;
                }
            default: return NO_SEQ;
        }
    }

    switch (omode) {
        case M68x::OM_r_r:
            if (!d1 || !(d0 || k0 == M68x::AM_address_register_direct)) return NO_SEQ;
            { u16 s = push_uop(cpu, UOP_ALU, op, ASRC_DR);
              if (write_back) (sz == 4) ? push_pf_tail_write_dr_waits(cpu, 4) : push_pf_tail_write_dr(cpu);
              else (sz == 4) ? push_pf_tail_no_write_waits(cpu, 2) : push_pf_tail_no_write(cpu);
              return s; }
        case M68x::OM_ea_r:
            if (!d1) return NO_SEQ;
            if (k0 == M68x::AM_immediate) {
                u16 s;
                if (sz == 4) {
                    s = push_uop(cpu, UOP_FETCH_IMM_HI);
                    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                    push_uop(cpu, UOP_FETCH_IMM_LO);
                    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                } else {
                    s = push_uop(cpu, UOP_FETCH_IMM);
                    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                }
                push_uop(cpu, UOP_ALU, op, ASRC_MEM);
                if (write_back) (sz == 4) ? push_pf_tail_write_dr_waits(cpu, 4) : push_pf_tail_write_dr(cpu);
                else (sz == 4) ? push_pf_tail_no_write_waits(cpu, 2) : push_pf_tail_no_write(cpu);
                return s;
            }
            if (!src_read_ok) return NO_SEQ;
            { u16 s = emit_ea_read(cpu, k0, sz, 0); push_uop(cpu, UOP_ALU, op, ASRC_MEM);
              if (write_back) (sz == 4) ? push_pf_tail_write_dr_waits(cpu, 2) : push_pf_tail_write_dr(cpu);
              else (sz == 4) ? push_pf_tail_no_write_waits(cpu, 2) : push_pf_tail_no_write(cpu);
              return s; }
        case M68x::OM_r_ea:
            if (!write_back || !d0) return NO_SEQ;
            if (!is_indirect_family(k1) && !is_ext1_family(k1)
                && k1 != M68x::AM_absolute_long_data) return NO_SEQ;
            { u16 s = emit_ea_read(cpu, k1, sz, 1); push_uop(cpu, UOP_ALU, op, ASRC_RMW);
              push_rmw_tail(cpu, sz);
              return s; }
        default: return NO_SEQ;
    }
}

template<M68x_kinds cpukind>
static void stash_last_read_for_cmpm(core<cpukind> &cpu)
{
    UOP &last = cpu.uop_pool[cpu.uop_pool_top - 1];
    if (last.op == UOP_RD3) last.op = UOP_RD3_CMPM;
    else last = {UOP_RD3_CMPM, 0, 0, 0};
}
