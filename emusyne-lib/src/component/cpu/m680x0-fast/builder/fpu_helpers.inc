template<M68x_kinds cpukind>
static void push_fpgen_wide_tail(core<cpukind> &cpu, u32 fmt, u8 prog = 0)
{
    if (fmt == 2) {
        push_uop(cpu, UOP_FPGEN_RD_CAP_HI, 0);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 2, prog); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_LO, 0);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 4, prog); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_HI, 1);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 6, prog); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_LO, 1);
    } else if (fmt == 0) {
        push_uop(cpu, UOP_FPGEN_RD_CAP_W, 0);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 4, prog); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_HI, 1);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 6, prog); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_LO, 1);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 8, prog); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_HI, 2);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 10, prog); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_LO, 2);
    } else {
        push_uop(cpu, UOP_FPGEN_RD_CAP_HI, 0);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 2, prog); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_LO, 0);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 4, prog); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_HI, 1);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 6, prog); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_LO, 1);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 8, prog); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_HI, 2);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 10, prog); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_LO, 2);
    }
    push_uop(cpu, UOP_PF0);
    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
    push_uop(cpu, UOP_FPGEN_JOIN);
}

template<M68x_kinds cpukind>
static u16 build_fpgen_wide_read_at(core<cpukind> &cpu, M68x::address_modes k, u32 fmt)
{
    const bool prog = (k == M68x::AM_program_counter_with_displacement ||
                       k == M68x::AM_program_counter_with_index);
    u16 start = static_cast<u16>(cpu.uop_pool_top);
    push_chk2cmp2_addr_path(cpu, k);
    push_uop(cpu, UOP_RD_AT, 2, prog ? 1 : 0, 0);
    push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
    push_fpgen_wide_tail(cpu, fmt, prog ? 1 : 0);
    return start;
}

template<M68x_kinds cpukind>
static u16 build_fpgen_wide_read(core<cpukind> &cpu, M68x::address_modes k, u32 fmt)
{
    const bool predec = (k == M68x::AM_address_register_indirect_with_predecrement);
    const u8 total_sz = (fmt == 2) ? 8u : 12u; // Double=8B, Extended/Packed=12B
    u16 start = push_uop(cpu, UOP_PF1);
    push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
    push_uop(cpu, UOP_RD_EA, total_sz, 0, predec ? 1 : 0);
    if (predec) { push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT); }
    push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
    if (fmt == 2) {
        push_uop(cpu, UOP_FPGEN_RD_CAP_HI, 0);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 2); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_LO, 0);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 4); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_HI, 1);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 6); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_LO, 1);
    } else if (fmt == 0) {
        // Extended: word@+0 sign+exponent. Byte offset +2..+3 is the reserved/unused padding word.
        push_uop(cpu, UOP_FPGEN_RD_CAP_W, 0);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 4); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_HI, 1);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 6); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_LO, 1);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 8); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_HI, 2);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 10); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_LO, 2);
    } else {
        push_uop(cpu, UOP_FPGEN_RD_CAP_HI, 0);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 2); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_LO, 0);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 4); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_HI, 1);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 6); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_LO, 1);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 8); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_HI, 2);
        push_uop(cpu, UOP_FPGEN_RD_SETUP, 10); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_FPGEN_RD_CAP_LO, 2);
    }
    push_uop(cpu, UOP_FPGEN_JOIN);
    return start;
}

template<M68x_kinds cpukind>
static void push_fpgen_write_bus(core<cpukind> &cpu, u8 sz)
{
    push_uop(cpu, UOP_FPGEN_WR_AT, sz);
    push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
    if (sz == 4) {
        push_uop(cpu, UOP_FPGEN_WR_LO);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
    }
}

template<M68x_kinds cpukind>
static void push_fpgen_write_refill(core<cpukind> &cpu)
{
    push_uop(cpu, UOP_PF0);
    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
    push_uop(cpu, UOP_PF0); push_pf_tail_no_write(cpu);
}

template<M68x_kinds cpukind>
static u16 build_fpgen_write(core<cpukind> &cpu, M68x::address_modes k, u8 sz, u8 write_count)
{
    u16 start;
    if (is_indirect_family(k)) {
        start = push_uop(cpu, UOP_FPGEN_WR_EA_SETUP, sz);
        if (k == M68x::AM_address_register_indirect_with_predecrement) {
            push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT);
        }
        push_uop(cpu, UOP_FPGEN_WR_PREP, 0);
        push_fpgen_write_bus(cpu, sz);
        for (u8 i = 1; i < write_count; i++) {
            push_uop(cpu, UOP_FPGEN_WR_EA_SETUP, sz);
            if (k == M68x::AM_address_register_indirect_with_predecrement) {
                push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT);
            }
            push_uop(cpu, UOP_FPGEN_WR_PREP, i);
            push_fpgen_write_bus(cpu, sz);
        }
        push_fpgen_write_refill(cpu);
        return start;
    }

    start = static_cast<u16>(cpu.uop_pool_top);
    for (u8 i = 0; i < write_count; i++) {
        if (i) push_uop(cpu, UOP_PF0);
        push_chk2cmp2_addr_path(cpu, k);
        push_uop(cpu, UOP_FPGEN_WR_PREP, i);
        push_fpgen_write_bus(cpu, sz);
    }
    push_fpgen_write_refill(cpu);
    return start;
}

// FMOVE FP->mem wide formats: Extended/Packed 12B, Double 8B.
template<M68x_kinds cpukind>
static u16 build_fpgen_wide_write(core<cpukind> &cpu, M68x::address_modes k, u32 fmtclass)
{
    const u8 total_sz = (fmtclass == 2) ? 8u : 12u;
    u16 start;
    if (is_indirect_family(k)) {
        start = push_uop(cpu, UOP_FPGEN_WR_EA_SETUP, total_sz);
        if (k == M68x::AM_address_register_indirect_with_predecrement) {
            push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT);
        }
        push_uop(cpu, UOP_FPGEN_WIDE_PREP);
    } else {
        start = static_cast<u16>(cpu.uop_pool_top);
        push_chk2cmp2_addr_path(cpu, k);
        push_uop(cpu, UOP_FPGEN_WIDE_PREP);
    }
    const u8 words = (fmtclass == 2) ? 4u : 6u;
    for (u8 w = 0; w < words; w++) {
        push_uop(cpu, UOP_FPGEN_WW_AT, static_cast<u8>(w * 2), w);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
    }
    push_fpgen_write_refill(cpu);
    return start;
}

// One 12-byte Extended-image transfer for FMOVEM FP registers.
template<M68x_kinds cpukind>
static u16 push_fpgen_fpe_read_block(core<cpukind> &cpu, u8 loop_back, u8 prog = 0)
{
    push_uop(cpu, UOP_FPGEN_RD_SETUP, 0, prog); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
    push_uop(cpu, UOP_FPGEN_RD_CAP_W, 0);
    push_uop(cpu, UOP_FPGEN_RD_SETUP, 4, prog); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
    push_uop(cpu, UOP_FPGEN_RD_CAP_HI, 1);
    push_uop(cpu, UOP_FPGEN_RD_SETUP, 6, prog); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
    push_uop(cpu, UOP_FPGEN_RD_CAP_LO, 1);
    push_uop(cpu, UOP_FPGEN_RD_SETUP, 8, prog); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
    push_uop(cpu, UOP_FPGEN_RD_CAP_HI, 2);
    push_uop(cpu, UOP_FPGEN_RD_SETUP, 10, prog); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
    push_uop(cpu, UOP_FPGEN_RD_CAP_LO, 2);
    return push_uop(cpu, UOP_FPGEN_FPE_LOAD, loop_back);
}

template<M68x_kinds cpukind>
static u16 push_fpgen_fpe_write_block(core<cpukind> &cpu)
{
    u16 last = 0;
    for (u8 w = 0; w < 6; w++) {
        push_uop(cpu, UOP_FPGEN_WW_AT, static_cast<u8>(w * 2), w);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2);
        last = push_uop(cpu, UOP_WR3);
    }
    return last;
}

template<M68x_kinds cpukind>
static u16 build_fpgen_fpe_loop(core<cpukind> &cpu, M68x::address_modes k, u8 eacode, bool write)
{
    const u16 start = static_cast<u16>(cpu.uop_pool_top);
    if (eacode == 3) push_chk2cmp2_addr_path(cpu, k);
    push_uop(cpu, UOP_FPGEN_FPE_INIT);
    const u16 step = push_uop(cpu, UOP_FPGEN_FPE_STEP, eacode, write ? 1 : 0, 0);
    u16 tail;
    if (write) {
        push_fpgen_fpe_write_block(cpu);
        tail = push_uop(cpu, UOP_FPGEN_FPE_AGAIN);
        cpu.uop_pool[tail].a = static_cast<u8>(tail - step + 1);
    } else {
        tail = push_fpgen_fpe_read_block(cpu, 0);
        cpu.uop_pool[tail].a = static_cast<u8>(tail - step + 1);
    }
    cpu.uop_pool[step].c = static_cast<u8>(tail - step);
    push_fpgen_write_refill(cpu);
    return start;
}

template<M68x_kinds cpukind>
static u16 build_fpgen_fpe_unroll(core<cpukind> &cpu, M68x::address_modes k, u8 count, bool write)
{
    const u16 start = static_cast<u16>(cpu.uop_pool_top);
    const u8 prog = (k == M68x::AM_program_counter_with_displacement ||
                     k == M68x::AM_program_counter_with_index) ? 1u : 0u;
    push_uop(cpu, UOP_FPGEN_FPE_INIT);
    for (u8 i = 0; i < count; i++) {
        if (i) push_uop(cpu, UOP_PF0);
        push_chk2cmp2_addr_path(cpu, k);
        push_uop(cpu, UOP_FPGEN_FPE_STEP, 5, write ? 1 : 0, 0);
        if (write) push_fpgen_fpe_write_block(cpu);
        else push_fpgen_fpe_read_block(cpu, 0, prog);
    }
    push_fpgen_write_refill(cpu);
    return start;
}

template<M68x_kinds cpukind>
static void push_fpgen_ctrl_one_read(core<cpukind> &cpu, M68x::address_modes k, u8 read_index)
{
    if (is_indirect_family(k)) {
        emit_ea_read(cpu, k, 4, 0);
    } else if (k == M68x::AM_immediate) {
        // Two stream reads per register.
        push_uop(cpu, UOP_PF1);
        push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_FETCH_IMM_HI);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_FETCH_IMM_LO);
    } else {
        push_uop(cpu, UOP_PF1);
        push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        emit_ea_read(cpu, k, 4, 0);
    }
    push_uop(cpu, UOP_FPGEN_CTRL_EXEC, read_index);
}

template<M68x_kinds cpukind>
static u16 build_fpgen_ctrl_read(core<cpukind> &cpu, M68x::address_modes k, u8 read_count)
{
    const u16 start = static_cast<u16>(cpu.uop_pool_top);
    if (is_indirect_family(k) || k == M68x::AM_immediate) {
        for (u8 i = 0; i < read_count; i++) push_fpgen_ctrl_one_read(cpu, k, i);
    } else {
        const bool prog = (k == M68x::AM_program_counter_with_displacement ||
                           k == M68x::AM_program_counter_with_index);
        for (u8 i = 0; i < read_count; i++) {
            if (i) push_uop(cpu, UOP_PF0);
            push_chk2cmp2_addr_path(cpu, k);
            if (k == M68x::AM_absolute_short_data) push_uop(cpu, UOP_FPGEN_EA_ZX16);
            push_uop(cpu, UOP_RD_AT, 4, prog ? 1 : 0, 0);
            push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_HI);
            push_uop(cpu, UOP_RD_LO, prog ? 1 : 0);
            push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_LO);
            push_uop(cpu, UOP_FPGEN_CTRL_EXEC, i);
        }
    }
    push_fpgen_write_refill(cpu);
    return start;
}
