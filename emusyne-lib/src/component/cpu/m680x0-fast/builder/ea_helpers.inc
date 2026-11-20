template<M68x_kinds cpukind>
static u16 push_uop(core<cpukind> &cpu, uop_op op, u8 a = 0, u8 b = 0, u8 c = 0)
{
    assert(cpu.uop_pool_top < UOP_POOL_MAX);
    u16 idx = static_cast<u16>(cpu.uop_pool_top);
    cpu.uop_pool[cpu.uop_pool_top++] = {static_cast<u16>(op), a, b, c};
    return idx;
}

template<M68x_kinds cpukind>
static u16 push_pf_tail_write_dr(core<cpukind> &cpu)
{
    u16 start = push_uop(cpu, UOP_PF1);
    push_uop(cpu, UOP_PF2);
    push_uop(cpu, UOP_PF3_DONE_WR);
    return start;
}

template<M68x_kinds cpukind>
static u16 push_pf_tail_no_write(core<cpukind> &cpu)
{
    u16 start = push_uop(cpu, UOP_PF1);
    push_uop(cpu, UOP_PF2);
    push_uop(cpu, UOP_PF3_DONE);
    return start;
}

template<M68x_kinds cpukind>
static u16 push_pf_tail_write_dr_waits(core<cpukind> &cpu, u32 waits)
{
    u16 start = push_uop(cpu, UOP_PF1);
    push_uop(cpu, UOP_PF2);
    push_uop(cpu, UOP_PF3);
    for (u32 i = 1; i < waits; i++) push_uop(cpu, UOP_WAIT);
    push_uop(cpu, UOP_WAIT_DONE_WR);
    return start;
}

template<M68x_kinds cpukind>
static u16 push_pf_tail_no_write_waits(core<cpukind> &cpu, u32 waits)
{
    u16 start = push_uop(cpu, UOP_PF1);
    push_uop(cpu, UOP_PF2);
    push_uop(cpu, UOP_PF3);
    for (u32 i = 1; i < waits; i++) push_uop(cpu, UOP_WAIT);
    push_uop(cpu, UOP_WAIT_DONE);
    return start;
}

template<M68x_kinds cpukind>
static u16 push_pf_tail_write_dr_dyn(core<cpukind> &cpu)
{
    u16 start = push_uop(cpu, UOP_PF1);
    push_uop(cpu, UOP_PF2);
    push_uop(cpu, UOP_PF3_DYNDONE_WR);
    push_uop(cpu, UOP_WAIT_DYN_DONE_WR);
    return start;
}

template<M68x_kinds cpukind>
static u16 push_pf_tail_no_write_dyn(core<cpukind> &cpu)
{
    u16 start = push_uop(cpu, UOP_PF1);
    push_uop(cpu, UOP_PF2);
    push_uop(cpu, UOP_PF3);
    push_uop(cpu, UOP_WAIT_DYN_DONE);
    return start;
}

template<M68x_kinds cpukind>
static u16 push_read_ea(core<cpukind> &cpu, u8 sz, bool predec, u8 ea_index = 0, u8 pc_bias_flag = 0)
{
    u16 start = push_uop(cpu, UOP_RD_EA, sz, ea_index, predec ? 1 : pc_bias_flag);
    if (predec) { push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT); }
    push_uop(cpu, UOP_RD1);
    push_uop(cpu, UOP_RD2);
    if (sz == 4) {
        push_uop(cpu, UOP_RD3_HI);
        push_uop(cpu, UOP_RD_LO);
        push_uop(cpu, UOP_RD1);
        push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_RD3_LO);
    } else {
        push_uop(cpu, UOP_RD3, sz);
    }
    return start;
}

template<M68x_kinds cpukind>
static void build_ea_ext1_bd_seq(core<cpukind> &cpu)
{
    cpu.SEQ_EA_EXT1_BD_WORD = push_uop(cpu, UOP_EA_EXT1_BD_FETCH);
    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
    push_uop(cpu, UOP_EA_EXT1_BD_APPLY_WORD);
    cpu.SEQ_EA_EXT1_BD_LONG = push_uop(cpu, UOP_EA_EXT1_BD_FETCH_HI);
    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
    push_uop(cpu, UOP_EA_EXT1_BD_FETCH_LO);
    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
    push_uop(cpu, UOP_EA_EXT1_BD_APPLY_LONG);

    cpu.SEQ_EA_EXT1_BD_WORD_DEFERRED = push_uop(cpu, UOP_EA_EXT1_BD_FETCH);
    push_uop(cpu, UOP_EA_EXT1_BD_APPLY_WORD);
    cpu.SEQ_EA_EXT1_BD_LONG_DEFERRED = push_uop(cpu, UOP_EA_EXT1_BD_FETCH_HI);
    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
    push_uop(cpu, UOP_EA_EXT1_BD_FETCH_LO);
    push_uop(cpu, UOP_EA_EXT1_BD_APPLY_LONG);
}

// 68020+ Bcc.L/BRA.L/BSR.L: displacement byte == 0xFF, 32-bit displacement.
template<M68x_kinds cpukind>
static void build_branch_long_seq(core<cpukind> &cpu)
{
    cpu.SEQ_BRANCH_LONG = push_uop(cpu, UOP_BRANCH_LONG_FETCH_HI);
    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
    push_uop(cpu, UOP_BRANCH_LONG_FETCH_LO);
}

template<M68x_kinds cpukind>
static void build_branch_pf2_suppress_seq(core<cpukind> &cpu)
{
    cpu.SEQ_BRANCH_PF2_SUPPRESS = push_uop(cpu, UOP_PF0);
    push_uop(cpu, UOP_PF1, 1);
    push_uop(cpu, UOP_PF2);
    push_uop(cpu, UOP_PF3_DONE);
}

template<M68x_kinds cpukind>
static void build_branch_selfloop_seq(core<cpukind> &cpu)
{
    cpu.SEQ_BRANCH_SELFLOOP = push_uop(cpu, UOP_BRANCH_SELFLOOP_DONE);
}

template<M68x_kinds cpukind>
static void build_ea_ext1_indirect_seqs_variant(core<cpukind> &cpu, u16 (&table)[3][3], bool deferred)
{
    for (u32 bd = 0; bd < 3; bd++) {
        for (u32 outer = 0; outer < 3; outer++) {
            u16 entry;
            bool bd_emits_first_uop = true;
            if (bd == 0) {
                entry = 0;
                bd_emits_first_uop = false;
            } else if (bd == 1) {
                entry = push_uop(cpu, UOP_EA_EXT1_IND_BD_FETCH);
                if (!deferred || outer != 0) { push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT); }
                push_uop(cpu, UOP_EA_EXT1_IND_BD_APPLY_WORD);
            } else {
                entry = push_uop(cpu, UOP_EA_EXT1_IND_BD_FETCH_HI);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                push_uop(cpu, UOP_EA_EXT1_IND_BD_FETCH_LO);
                if (!deferred || outer != 0) { push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT); }
                push_uop(cpu, UOP_EA_EXT1_IND_BD_APPLY_LONG);
            }
            if (outer == 0) {
                push_uop(cpu, UOP_EA_EXT1_IND_RD_HI, 1);
                if (!bd_emits_first_uop) entry = cpu.uop_pool_top - 1;
            } else if (outer == 1) {
                push_uop(cpu, UOP_EA_EXT1_IND_OUTER_FETCH);
                if (!bd_emits_first_uop) entry = cpu.uop_pool_top - 1;
                if (!deferred) { push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT); }
                push_uop(cpu, UOP_EA_EXT1_IND_OUTER_APPLY_WORD);
                push_uop(cpu, UOP_EA_EXT1_IND_RD_HI, 0);
            } else {
                push_uop(cpu, UOP_EA_EXT1_IND_OUTER_FETCH_HI);
                if (!bd_emits_first_uop) entry = cpu.uop_pool_top - 1;
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                push_uop(cpu, UOP_EA_EXT1_IND_OUTER_FETCH_LO);
                if (!deferred) { push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT); }
                push_uop(cpu, UOP_EA_EXT1_IND_OUTER_APPLY_LONG);
                push_uop(cpu, UOP_EA_EXT1_IND_RD_HI, 0);
            }
            push_uop(cpu, UOP_EA_EXT1_IND_RD1);
            push_uop(cpu, UOP_EA_EXT1_IND_RD2);
            push_uop(cpu, UOP_EA_EXT1_IND_RD_LO);
            push_uop(cpu, UOP_EA_EXT1_IND_RD1B);
            push_uop(cpu, UOP_EA_EXT1_IND_RD2B);
            push_uop(cpu, UOP_EA_EXT1_IND_APPLY);
            table[bd][outer] = entry;
        }
    }
}

template<M68x_kinds cpukind>
static void build_ea_ext1_indirect_seqs(core<cpukind> &cpu)
{
    build_ea_ext1_indirect_seqs_variant(cpu, cpu.SEQ_EA_EXT1_IND, false);
    build_ea_ext1_indirect_seqs_variant(cpu, cpu.SEQ_EA_EXT1_IND_DEFERRED, true);
    // Misaligned pointer-read, odd address: byte@ea LDS -> word@ea+1 -> byte@ea+3 UDS
    cpu.SEQ_EA_EXT1_IND_MRD = push_uop(cpu, UOP_EA_EXT1_IND_MRD_SETUP0);
    push_uop(cpu, UOP_EA_EXT1_IND_RD1);
    push_uop(cpu, UOP_EA_EXT1_IND_RD2);
    push_uop(cpu, UOP_EA_EXT1_IND_MRD_CAP0);
    push_uop(cpu, UOP_EA_EXT1_IND_RD1);
    push_uop(cpu, UOP_EA_EXT1_IND_RD2);
    push_uop(cpu, UOP_EA_EXT1_IND_MRD_CAP1);
    push_uop(cpu, UOP_EA_EXT1_IND_RD1);
    push_uop(cpu, UOP_EA_EXT1_IND_RD2);
    push_uop(cpu, UOP_EA_EXT1_IND_MRD_APPLY);
    cpu.SEQ_MOVEM_MRD_READ = push_uop(cpu, UOP_RD1);
    push_uop(cpu, UOP_RD2);
    push_uop(cpu, UOP_MOVEM_MRD_CAP0);
    push_uop(cpu, UOP_RD1);
    push_uop(cpu, UOP_RD2);
    push_uop(cpu, UOP_MOVEM_MRD_CAP1);
    push_uop(cpu, UOP_RD1);
    push_uop(cpu, UOP_RD2);
    push_uop(cpu, UOP_MOVEM_MRD_DONE);
}

template<M68x_kinds cpukind>
static void build_ea_ext1_preshift_seq(core<cpukind> &cpu)
{
    cpu.SEQ_EA_EXT1_PRESHIFT = push_uop(cpu, UOP_EA_EXT1_PRESHIFT_PF1);
    push_uop(cpu, UOP_EA_EXT1_PRESHIFT_PF2);
    push_uop(cpu, UOP_EA_EXT1_PRESHIFT_DONE);
}

// real 68010/68020 hardware reads SOURCE data using the extension word already latched, with no
// queue shift first. The queue only advances afterward, becoming the DEST's own extension-word
// fetch when the dest needs one. 68000 real hardware is opposite: dest's own ext word fetched
// BEFORE the source read.
template<M68x_kinds cpukind>
static u16 push_read_ext1(core<cpukind> &cpu, u8 sz, u8 ea_index, bool index_penalty, bool program_read = false, u8 abs_kind = 0, u8 shift_mode = 0)
{
    u16 start = push_uop(cpu, UOP_EA_EXT1, (shift_mode != 0 ? 1 : 0) | 0x02, ea_index, sz);
    if (index_penalty) { push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT); }
    if (shift_mode == 0) { push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT); }
    const u8 pc_adj_words = (cpukind >= M68K_M68010) ? 1 : abs_kind;
    push_uop(cpu, UOP_RD_AT, sz, program_read ? 1 : 0, pc_adj_words);
    push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
    if (sz == 4) {
        push_uop(cpu, UOP_RD3_HI);
        push_uop(cpu, UOP_RD_LO, program_read ? 1 : 0);
        push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_RD3_LO);
    } else {
        push_uop(cpu, UOP_RD3, sz);
    }
    if (shift_mode == 1) { push_uop(cpu, UOP_PF0, 4); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT); }
    return start;
}

template<M68x_kinds cpukind>
static u16 push_branch_tail(core<cpukind> &cpu)
{
    u16 start = push_uop(cpu, UOP_WAIT_DYN);
    push_uop(cpu, UOP_PF0);
    push_uop(cpu, UOP_PF1);
    push_uop(cpu, UOP_PF2);
    push_uop(cpu, UOP_PF3_LOOP);
    return start;
}


static bool is_indirect_family(M68x::address_modes k)
{
    return k == M68x::AM_address_register_indirect
        || k == M68x::AM_address_register_indirect_with_postincrement
        || k == M68x::AM_address_register_indirect_with_predecrement;
}
static bool is_ext1_family(M68x::address_modes k)
{
    return k == M68x::AM_address_register_indirect_with_displacement
        || k == M68x::AM_absolute_short_data
        || k == M68x::AM_address_register_indirect_with_index;
}
static bool is_pcrel_family(M68x::address_modes k)
{
    return k == M68x::AM_program_counter_with_displacement
        || k == M68x::AM_program_counter_with_index;
}

template<M68x_kinds cpukind>
static u16 push_read_absl(core<cpukind> &cpu, u8 sz, u8 ea_index)
{
    u16 start = push_uop(cpu, UOP_EA_ABSL, 0, ea_index);
    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3);
    push_uop(cpu, UOP_EA_ABSL_LO, 1, sz);
    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_ABSL_END);
    push_uop(cpu, UOP_RD_AT, sz, 0, 2);
    push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
    if (sz == 4) {
        push_uop(cpu, UOP_RD3_HI);
        push_uop(cpu, UOP_RD_LO);
        push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_RD3_LO);
    } else {
        push_uop(cpu, UOP_RD3, sz);
    }
    return start;
}

template<M68x_kinds cpukind>
static u16 emit_ea_read(core<cpukind> &cpu, M68x::address_modes k, u8 sz, u8 idx)
{
    switch (k) {
        case M68x::AM_address_register_indirect:
        case M68x::AM_address_register_indirect_with_postincrement:
            return push_read_ea(cpu, sz, false, idx);
        case M68x::AM_address_register_indirect_with_predecrement:
            return push_read_ea(cpu, sz, true, idx);
        case M68x::AM_address_register_indirect_with_displacement:
            return push_read_ext1(cpu, sz, idx, false);
        case M68x::AM_absolute_short_data:
            return push_read_ext1(cpu, sz, idx, false, false, 1);
        case M68x::AM_address_register_indirect_with_index:
            return push_read_ext1(cpu, sz, idx, true);
        case M68x::AM_program_counter_with_displacement:
            return push_read_ext1(cpu, sz, idx, false, true);
        case M68x::AM_program_counter_with_index:
            return push_read_ext1(cpu, sz, idx, true, true);
        default:
            return push_read_absl(cpu, sz, idx);
    }
}

template<M68x_kinds cpukind>
static u16 emit_ea_ea_src_read(core<cpukind> &cpu, M68x::address_modes k, u8 sz, bool dest_needs_ext_fetch)
{
    const u8 shift_mode = dest_needs_ext_fetch ? 1 : 2;
    switch (k) {
        case M68x::AM_address_register_indirect_with_displacement:
            return push_read_ext1(cpu, sz, 0, false, false, 1, shift_mode);
        case M68x::AM_absolute_short_data:
            return push_read_ext1(cpu, sz, 0, false, false, 1, shift_mode);
        case M68x::AM_address_register_indirect_with_index:
            return push_read_ext1(cpu, sz, 0, true, false, 1, shift_mode);
        case M68x::AM_program_counter_with_displacement:
            return push_read_ext1(cpu, sz, 0, false, true, 1, shift_mode);
        case M68x::AM_program_counter_with_index:
            return push_read_ext1(cpu, sz, 0, true, true, 1, shift_mode);
        default:
            return emit_ea_read(cpu, k, sz, 0);
    }
}

template<M68x_kinds cpukind>
static u16 push_move_write_ext1(core<cpukind> &cpu, u8 sz, u8 ea_index, bool index_penalty, u8 src = ASRC_DR, bool skip_shift = false)
{
    u16 start = push_uop(cpu, UOP_EA_EXT1, (skip_shift ? 1 : 0) | (skip_shift ? 0 : 0x02), ea_index, sz);
    if (index_penalty) { push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT); }
    if (!skip_shift) { push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT); }
    push_uop(cpu, UOP_WR_MOVE_AT, sz, src);
    push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
    if (sz == 4) { push_uop(cpu, UOP_WR_RMW_LO); push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3); }
    if (skip_shift) { push_uop(cpu, UOP_PF0, 4); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT); }
    push_uop(cpu, UOP_PF0); push_pf_tail_no_write(cpu);
    return start;
}

template<M68x_kinds cpukind>
static u16 push_move_write_absl(core<cpukind> &cpu, u8 sz, u8 ea_index, u8 src = ASRC_DR)
{
    u16 start = push_uop(cpu, UOP_EA_ABSL, 0, ea_index);
    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3);
    push_uop(cpu, UOP_EA_ABSL_LO, 1, sz);
    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_ABSL_END);
    push_uop(cpu, UOP_WR_MOVE_AT, sz, src);
    push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
    if (sz == 4) { push_uop(cpu, UOP_WR_RMW_LO); push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3); }
    push_uop(cpu, UOP_PF0); push_pf_tail_no_write(cpu);
    return start;
}

template<M68x_kinds cpukind>
static u16 push_move_write_absl_mem(core<cpukind> &cpu, u8 sz)
{
    u16 start = push_uop(cpu, UOP_EA_ABSL);
    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_ABSL_ASM);
    push_uop(cpu, UOP_WR_MOVE_AT, sz, ASRC_MEM);
    push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
    if (sz == 4) { push_uop(cpu, UOP_WR_RMW_LO); push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3); }
    push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
    push_uop(cpu, UOP_PF0); push_pf_tail_no_write(cpu);
    return start;
}

template<M68x_kinds cpukind>
static void push_moves_read_bus_tail(core<cpukind> &cpu, u8 sz)
{
    push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
    if (sz == 4) {
        push_uop(cpu, UOP_RD3_HI);
        push_uop(cpu, UOP_MOVES_RD_LO);
        push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_RD3_LO);
    } else {
        push_uop(cpu, UOP_RD3, sz);
    }
}

template<M68x_kinds cpukind>
static void push_moves_write_bus_tail(core<cpukind> &cpu, u8 sz)
{
    push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
    if (sz == 4) {
        push_uop(cpu, UOP_MOVES_WR_LO);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
    }
    push_uop(cpu, UOP_PF0); push_pf_tail_no_write(cpu);
}

template<M68x_kinds cpukind>
static void push_moves_read_path(core<cpukind> &cpu, M68x::address_modes k, u8 sz)
{
    if (k == M68x::AM_address_register_indirect ||
        k == M68x::AM_address_register_indirect_with_postincrement ||
        k == M68x::AM_address_register_indirect_with_predecrement) {
        push_uop(cpu, UOP_MOVES_RD_SETUP, sz);
    } else if (k == M68x::AM_absolute_long_data) {
        push_uop(cpu, UOP_EA_ABSL, 0, 0);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3);
        push_uop(cpu, UOP_EA_ABSL_LO);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_ABSL_END);
        push_uop(cpu, UOP_MOVES_RD_AT, sz);
    } else {
        push_uop(cpu, UOP_EA_EXT1, 0, 0);
        if (k == M68x::AM_address_register_indirect_with_index) {
            push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT);
        }
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_MOVES_RD_AT, sz);
    }
    push_moves_read_bus_tail(cpu, sz);
}

template<M68x_kinds cpukind>
static void push_moves_write_path(core<cpukind> &cpu, M68x::address_modes k, u8 sz)
{
    if (k == M68x::AM_address_register_indirect ||
        k == M68x::AM_address_register_indirect_with_postincrement ||
        k == M68x::AM_address_register_indirect_with_predecrement) {
        push_uop(cpu, UOP_MOVES_WR_SETUP, sz);
    } else if (k == M68x::AM_absolute_long_data) {
        push_uop(cpu, UOP_EA_ABSL, 0, 0);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3);
        push_uop(cpu, UOP_EA_ABSL_LO);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_ABSL_END);
        push_uop(cpu, UOP_MOVES_WR_AT, sz);
    } else {
        push_uop(cpu, UOP_EA_EXT1, 0, 0);
        if (k == M68x::AM_address_register_indirect_with_index) {
            push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT);
        }
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_MOVES_WR_AT, sz);
    }
    push_moves_write_bus_tail(cpu, sz);
}

template<M68x_kinds cpukind>
static void push_chk2cmp2_read_tail(core<cpukind> &cpu, u8 sz, bool program_read)
{
    push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
    if (sz == 4) {
        push_uop(cpu, UOP_RD3_HI);
        push_uop(cpu, UOP_RD_LO, program_read ? 1 : 0);
        push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_RD3_LO);
    } else {
        push_uop(cpu, UOP_RD3, sz);
    }
}

template<M68x_kinds cpukind>
static u16 push_chk_ext1_read(core<cpukind> &cpu, M68x::address_modes k, u8 sz)
{
    const u8 ea_ext1_flags = (cpukind == M68K_M68010) ? 0x85 : 0x81;
    u16 seq = push_uop(cpu, UOP_EA_EXT1, ea_ext1_flags, 0);
    if (k == M68x::AM_address_register_indirect_with_index ||
        k == M68x::AM_program_counter_with_index) {
        push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT);
    }
    // PC-relative EAs read their bounds operand with the PROGRAM function code, not DATA.
    const bool program_read = k == M68x::AM_program_counter_with_displacement ||
                               k == M68x::AM_program_counter_with_index;
    // 68020+ never takes the data-access address-error path.
    push_uop(cpu, UOP_RD_AT, sz, program_read ? 1 : 0, 1);
    push_chk2cmp2_read_tail(cpu, sz, program_read);
    return seq;
}

// The bounds reads are real DATA accesses and must come first, matching the reference transaction
// order: [EA extension] [lower bound] [upper bound] [next-instruction prefetch...].
template<M68x_kinds cpukind>
static void push_chk2cmp2_addr_path(core<cpukind> &cpu, M68x::address_modes k)
{
    if (k == M68x::AM_address_register_indirect) return;
    // The word after the opcode is the register/size extension word; the EA's OWN extension
    // word(s), if any, come next.
    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
    if (k == M68x::AM_absolute_long_data) {
        push_uop(cpu, UOP_EA_ABSL, 0, 0);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3);
        push_uop(cpu, UOP_EA_ABSL_LO);
        return;
    }
    push_uop(cpu, UOP_EA_EXT1, 1, 0);
    if (k == M68x::AM_address_register_indirect_with_index ||
        k == M68x::AM_program_counter_with_index) {
        push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT);
    }
}
