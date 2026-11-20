template<M68x_kinds cpukind>
inline void core<cpukind>::enter_group12(u32 vector, i32 wait_cycles, u32 pc, bool net_flat)
{
    if constexpr (cpu_traits<cpukind>::table_timing)
        pending_cycle_charge += static_cast<i64>(cpu_traits<cpukind>::exc_cycle_table[vector & 0xFF]) - ((net_flat && ins) ? ins->base_cycles : 0);
    exc.vector = vector;
    exc.pc = pc - 2;
    exc.sr = get_SR();
    exc.format = 0;
    // 68010+ frames gain a format/vector word (2 extra bytes).
    dec_SSP(cpu_type >= M68K_M68010 ? 8 : 6);
    exc.base = get_SSP();
    state.exception.group12.base_addr = exc.base;
    set_SR((exc.sr & 0x5FFF) | 0x2000, 1);
    waits = wait_cycles;
    in_group12 = 1;
    uop_pc = SEQ_EXC_G12 + (wait_cycles == 0 ? 1 : 0);
}

template<M68x_kinds cpukind>
inline void core<cpukind>::enter_group12_format2(u32 vector, i32 wait_cycles, u32 pc, u32 instruction_pc, bool net_flat)
{
    if constexpr (cpu_traits<cpukind>::table_timing)
        pending_cycle_charge += static_cast<i64>(cpu_traits<cpukind>::exc_cycle_table[vector & 0xFF]) - ((net_flat && ins) ? ins->base_cycles : 0);
    exc.vector = vector;
    exc.pc = pc;
    exc.sr = get_SR();
    exc.addr = instruction_pc;
    exc.format = 2;
    dec_SSP(12);
    exc.base = get_SSP();
    state.exception.group12.base_addr = exc.base;
    set_SR((exc.sr & 0x5FFF) | 0x2000, 1);
    waits = wait_cycles;
    in_group12 = 1;
    uop_pc = SEQ_EXC_G12F2 + (wait_cycles == 0 ? 1 : 0);
}

// 68040 access fault: vector 2, format $7 frame, 30 words. Stacked PC = CONTINUATION point: the
// faulted access rides in the frame's FA/writeback fields and the instruction is otherwise
// complete; RTE resumes at the NEXT instruction. The Quadra ROM's hardware probes depend on this:
// a restart-model PC refaults the probe forever. A translation fault DURING exception processing
// is a double bus fault: halt, like real silicon.
template<M68x_kinds cpukind>
inline void core<cpukind>::enter_access_fault(u32 fault_addr, u32 fc, bool write, u32 size, bool atc)
{
    if (in_group0 || in_group12) { halted = 1; return; }
    if constexpr (cpu_traits<cpukind>::table_timing)
        pending_cycle_charge += static_cast<i64>(cpu_traits<cpukind>::exc_cycle_table[2]) - (ins ? ins->base_cycles : 0);
    exc.vector = 2;
    exc.pc = regs.PC - 4;
    exc.sr = get_SR();
    exc.format = 7;
    exc.addr = fault_addr;
    exc.fa = fault_addr;
    // SSW: ATC(10) set; RW(8) 1=read; SZ(6-5) 1=byte 2=word 0=long; TM(2-0) = the access's
    // function code.
    const u32 sz_bits = (size == 1) ? 1u : (size == 2) ? 2u : 0u;
    exc.ssw = (atc ? (1u << 10) : 0u) | (write ? 0u : (1u << 8)) | (sz_bits << 5) | (fc & 7);
    dec_SSP(60);
    exc.base = get_SSP();
    state.exception.group12.base_addr = exc.base;
    set_SR((exc.sr & 0x5FFF) | 0x2000, 1);
    waits = 1;
    in_group12 = 1;
    uop_pc = SEQ_EXC_AF;
}

template<M68x_kinds cpukind>
inline void core<cpukind>::enter_group0(u32, i32, u32)
{
    set_SR((exc.sr & 0b0000011100011111) | 0x2000, 1);
    if constexpr (cpukind == M68K_M68010) {
        // 68010 address/bus error = format $8 = 29-word frame (58 bytes).
        dec_SSP(58);
        exc.format = 8;
        exc.base = get_SSP();
        state.exception.group0.base_addr = exc.base;
        waits = 4;
        in_group0 = 1;
        uop_pc = SEQ_EXC_G0;
        return;
    }
    if constexpr (cpukind >= M68K_M68020) {
        // 68020/040 address error = format $B = 46-word frame (92 bytes).
        dec_SSP(92);
        exc.format = 0xB;
        exc.base = get_SSP();
        state.exception.group0.base_addr = exc.base;
        waits = 4;
        in_group0 = 1;
        uop_pc = SEQ_EXC_G0;
        return;
    }
    dec_SSP(14);
    exc.base = get_SSP();
    state.exception.group0.base_addr = exc.base;
    waits = 4;
    in_group0 = 1;
    uop_pc = SEQ_EXC_G0;
}

template<M68x_kinds cpukind>
inline void core<cpukind>::enter_irq()
{
    state.exception.interrupt.on_next_instruction = false;
    exc.pc = regs.PC - 4;
    exc.sr = get_SR();
    dec_SSP(cpu_type >= M68K_M68010 ? 8 : 6);
    exc.base = get_SSP();
    state.exception.group12.base_addr = exc.base;
    set_SR((exc.sr & 0x5FFF) | 0x2000, 1);
    if (regs.SR.I < state.exception.interrupt.new_I) regs.SR.I = state.exception.interrupt.new_I;
    waits = 6;
    in_group12 = 1;
    uop_pc = SEQ_IRQ;
}

template<M68x_kinds cpukind>
inline u32 core<cpukind>::fault_imm_words() const
{
    switch (ins->family) {
        case FAM_ADDI: case FAM_SUBI: case FAM_ANDI: case FAM_ORI: case FAM_EORI: case FAM_CMPI:
            return (ins->sz == 4) ? 2u : 1u;
        default: return 0;
    }
}

template<M68x_kinds cpukind>
inline void core<cpukind>::prefetch_stage_program_fetch()
{
    prefetch_policy<cpukind>::stage_program_fetch(*this);
}

template<M68x_kinds cpukind>
inline void core<cpukind>::prefetch_deassert_fetch()
{
    prefetch_policy<cpukind>::deassert_program_fetch(*this);
}

template<M68x_kinds cpukind>
inline void core<cpukind>::prefetch_latch_bus_word_from_pins()
{
    prefetch_deassert_fetch();
    state.bus_cycle.data = pins.D & 0xFFFF;
}

template<M68x_kinds cpukind>
inline void core<cpukind>::prefetch_commit_latched_word()
{
    prefetch_policy<cpukind>::commit_fetched_word(*this, state.bus_cycle.data);
}

template<M68x_kinds cpukind>
inline void core<cpukind>::prefetch_complete_shift_from_pins()
{
    prefetch_latch_bus_word_from_pins();
    prefetch_commit_latched_word();
}

template<M68x_kinds cpukind>
inline void core<cpukind>::prefetch_reload_ir_latched_word()
{
    regs.IR = state.bus_cycle.data & 0xFFFF;
    prefetch_advance_consumed_word();
}

template<M68x_kinds cpukind>
inline void core<cpukind>::prefetch_reload_irc_latched_word()
{
    regs.IRC = state.bus_cycle.data & 0xFFFF;
    prefetch_advance_consumed_word();
}

template<M68x_kinds cpukind>
inline void core<cpukind>::prefetch_advance_consumed_word()
{
    prefetch_policy<cpukind>::advance_consumed_word(*this);
}

template<M68x_kinds cpukind>
inline void core<cpukind>::pf0_pins()
{
    prefetch_stage_program_fetch();
}

template<M68x_kinds cpukind>
inline void core<cpukind>::bus_deassert()
{
    prefetch_deassert_fetch();
}

template<M68x_kinds cpukind>
inline void core<cpukind>::movem_writeback_pf0()
{
    const auto k = ins->ea[0].kind;
    if (k == M68x::AM_address_register_indirect_with_predecrement ||
        k == M68x::AM_address_register_indirect_with_postincrement)
        regs.A[ins->ea[0].reg] = state.op[0].addr;
    pf0_pins();
}

template<M68x_kinds cpukind>
inline void core<cpukind>::movem_dummy_rd0()
{
    const u32 ea = state.op[0].addr;
    const bool prog = (ins->ea[0].kind == M68x::AM_program_counter_with_displacement
                    || ins->ea[0].kind == M68x::AM_program_counter_with_index);
    state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
    pins.FC = MAKE_FC(prog ? 1 : 0); pins.RW = 0; pins.Addr = ea & cpu_traits<cpukind>::address_mask; pins.UDS = pins.LDS = 1;
}

template<M68x_kinds cpukind>
template<bool do_debug>
inline void core<cpukind>::decode_uops()
{
    in_group0 = in_group12 = 0;
    misalign_step = 0;
    misalign_fc = 0xFF; // MOVES sets SFC/DFC per access
    scc_suppress_read = 0;
    ea_deref_was_indirect = 0;
    regs.IRD = regs.IR;
    last_decode = regs.IR & 0xFFFF;
    last_decode_pc = regs.PC - 4;
    ins = &decoded[last_decode];
    if constexpr (do_debug) {
        debug.ins_PC = regs.PC - 4;
        ins_decoded = 1;
    }
    regs.SR.T = regs.next_SR_T;
    ea_ext1_indirect_is_program = false;
    ea_ext1_refill_rewind = false;
    ea_ext1_refill_rewind_arm = false;
    if constexpr (cpukind == M68K_M68040) {
        if ((ins->opcode & 0xFF00) == 0xF200) fpu_just_reset = false;
    }
    uop_pc = seq_table[ins->opcode];
    if (opcode_priv[ins->opcode] && !regs.SR.S)
        exception_policy<cpukind>::enter_privilege_violation(*this);
    if constexpr (do_debug) trace_format();
}

template<M68x_kinds cpukind>
template<bool do_debug>
inline void core<cpukind>::end_instruction()
{
    if constexpr (cpu_traits<cpukind>::table_timing) {
        if (ins) pending_cycle_charge += ins->base_cycles;
        dyn_cycle_extra = 0;
    }
    if constexpr (do_debug) {
        if (testing) { ins_decoded = 1; uop_pc = SEQ_PARKED; return; }
    }
    if (state.exception.interrupt.on_next_instruction) {
        if constexpr (do_debug) DBG_EVENT(dbg.events.IRQ);
        exception_policy<cpukind>::enter_interrupt(*this);
        return;
    }
    decode_uops<do_debug>();
}

template<M68x_kinds cpukind>
inline void core<cpukind>::begin_instruction() { decode_uops<false>(); }

template<M68x_kinds cpukind>
inline void core<cpukind>::trigger_address_error(u32 addr, u32 rw, bool program, u32 pre_idles, u32 pc_adj, i32 redirect)
{
    // Real 68k hardware: a bus/address error occurring while ALREADY processing a bus/address
    // error is a double bus fault: the CPU halts outright instead of attempting a second frame
    // push, Motorola PRMs, "Bus Error/Address Error During Exception Processing". The halt
    // condition is specifically "during exception processing of a bus error, address error, or
    // RESET", not any exception whatsoever. A true halt needs a RESET, unlike STOP.
    if (in_group0) {
        pins.FC = MAKE_FC(program ? 1 : 0);
        pins.LDS = pins.UDS = 1;
        pins.RW = rw;
        pins.Addr = regs.PC & cpu_traits<cpukind>::address_mask;
        state.bus_cycle.addr = regs.PC & cpu_traits<cpukind>::address_mask;
        uop_pc = SEQ_DOUBLE_FAULT_HALT;
        return;
    }
    if constexpr (cpu_traits<cpukind>::table_timing) {
        pending_cycle_charge += static_cast<i64>(cpu_traits<cpukind>::exc_cycle_table[M68x::IV_address_error]);
        if (ins) pending_cycle_charge -= ins->base_cycles + dyn_cycle_extra;
        dyn_cycle_extra = 0;
    }
    exc.vector = M68x::IV_address_error;
    exc.addr = addr;
    exc.ir = ins->opcode;
    if constexpr (cpukind == M68K_M68000) {
        exc.pc = last_decode_pc + 2 + pc_adj;
    } else {
        exc.pc = program ? addr : (last_decode_pc + 2 + pc_adj);
    }
    exc.sr = get_SR();
    // Real 68000 hardware genuinely encodes opcode bits in the upper SSW field.
    if constexpr (cpukind == M68K_M68000) {
        exc.first_word = MAKE_FC(program ? 1 : 0) | (static_cast<u32>(am_in_group0_or_1()) << 3)
                       | ((rw ^ 1) << 4) | (ins->opcode & 0xFFE0);
    } else {
        exc.first_word = MAKE_FC(program ? 1 : 0) | (static_cast<u32>(am_in_group0_or_1()) << 3)
                       | ((rw ^ 1) << 4);
    }
    in_group0 = 1;
    if (pre_idles == 0) {
        pins.RW = rw;
        pins.FC = MAKE_FC(program ? 1 : 0);
        pins.Addr = addr & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1;
        pins.AS = 0;
        state.bus_cycle.addr = addr;
        uop_pc = SEQ_FAULT;
    } else {
        waits = pre_idles;
        uop_pc = SEQ_FAULT_PRE;
    }
}
