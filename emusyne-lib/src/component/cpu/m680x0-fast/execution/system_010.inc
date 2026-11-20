    case UOP_RTD_FETCH_DISP:
        state.op[1].val = regs.IRC & 0xFFFF;
        prefetch_stage_program_fetch();
        break;

    case UOP_RTD_JMP_PF0:
        regs.A[7] += static_cast<u32>(static_cast<i32>(static_cast<i16>(state.op[1].val)));
        regs.PC = state.op[0].val;
        regs.IPC = regs.PC;
        if (regs.PC & 1) { exc_policy::enter_address_error(*this, regs.PC, 0, true); break; }
        pf_count = 2;
        pf0_pins();
        break;

    // 68010+ MOVE FROM CCR: the low byte, upper byte 0.
    case UOP_FROM_CCR: {
        state.instruction.result = get_SR() & 0xFF;
        if (u.b == ASRC_DR) { set_dr(ins->ea[0].reg, state.instruction.result, 2); waits = 2; }
        prefetch_stage_program_fetch();
        break;
    }

    // 68010+ MOVEC. Extension word: bit15 = 0(Dn)/1(An), bits14-12 = register number,
    // bits11-0 = control register select: 0x000=SFC, 0x001=DFC, 0x800=USP, 0x801=VBR on
    // 68010; 68020+ adds CACR/CAAR/MSP/ISP. MOVEC is privileged.
    case UOP_MOVEC_FETCH_EXT:
        state.op[0].val = regs.IRC & 0xFFFF;
        prefetch_stage_program_fetch();
        break;

    case UOP_MOVEC_RC_TO_RN: {
        const u32 ext = state.op[0].val;
        const u32 reg_num = (ext >> 12) & 7;
        const bool is_an = (ext & 0x8000) != 0;
        const u32 sel = ext & 0xFFF;
        u32 val = 0;
        if (!cpu_policy::read_movec_reg(*this, sel, val)) { exc_policy::enter_illegal_extension_word(*this); break; }
        if (is_an) regs.A[reg_num] = val; else regs.D[reg_num] = val;
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_MOVEC_RN_TO_RC: {
        const u32 ext = state.op[0].val;
        const u32 reg_num = (ext >> 12) & 7;
        const bool is_an = (ext & 0x8000) != 0;
        const u32 sel = ext & 0xFFF;
        const u32 val = is_an ? regs.A[reg_num] : regs.D[reg_num];
        if (!cpu_policy::write_movec_reg(*this, sel, val)) { exc_policy::enter_illegal_extension_word(*this); break; }
        prefetch_stage_program_fetch();
        break;
    }

    // 68010+ MOVES. Ext word: bit15=A/D select, bits14-12=register number, bit11=dr:
    // 0=EA->Rn using SFC, 1=Rn->EA using DFC.
    case UOP_MOVES_FETCH_EXT:
        moves_ext = regs.IRC & 0xFFFF;
        prefetch_stage_program_fetch();
        break;

    // Direction: dr, ext-word bit11. Unlike MOVEC's two opcodes, MOVES has ONE opcode for both
    // directions.
    case UOP_MOVES_DISPATCH:
        if (moves_ext & 0x0800) uop_pc += u.b;
        break;

    case UOP_MOVES_RD_SETUP: {
        const u32 sz = u.a;
        const u32 reg = ins->ea[0].reg;
        const auto kind = ins->ea[0].kind;
        const u32 adj = (sz == 1 && reg == 7) ? 2 : sz;
        const u32 ea = (kind == AM_address_register_indirect_with_predecrement) ? regs.A[reg] - adj : regs.A[reg];
        if (kind == AM_address_register_indirect_with_predecrement) regs.A[reg] = ea;
        else if (kind == AM_address_register_indirect_with_postincrement) regs.A[reg] += adj;
        state.op[0].addr = ea;
        if constexpr (cpukind >= M68K_M68020) {
            if ((ea & 1) && (sz == 4 || sz == 2)) {
                misalign_ea = ea; misalign_acc = 0; misalign_prog = 0; misalign_fc = static_cast<u8>(regs.SFC);
                state.bus_cycle.addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.FC = static_cast<u8>(regs.SFC); pins.RW = 0; pins.Addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.UDS = 0; pins.LDS = 1;
                misalign_step = (sz == 4) ? 3 : 2; misalign_is_long = (sz == 4);
                break;
            }
        }
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = static_cast<u8>(regs.SFC);
        pins.RW = 0;
        pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        if (sz == 1) { pins.UDS = (ea & 1) ? 0 : 1; pins.LDS = (ea & 1) ? 1 : 0; }
        else { pins.UDS = pins.LDS = 1; }
        break;
    }

    case UOP_MOVES_RD_AT: {
        if (ea_ext1_need_bd_fetch) {
            ea_ext1_need_bd_fetch = false;
            ea_ext1_bd_return_pc = uop_pc - 1;
            uop_pc = (ea_ext1_bdsize == 3) ? SEQ_EA_EXT1_BD_LONG : SEQ_EA_EXT1_BD_WORD;
            break;
        }
        if (ea_ext1_need_indirect) {
            ea_ext1_need_indirect = false;
            ea_ext1_indirect_return_pc = uop_pc - 1;
            const u32 bd_i = ea_ext1_bdsize >= 2 ? ea_ext1_bdsize - 1 : 0;
            const u32 outer_i = (ea_ext1_iis & 3) ? (ea_ext1_iis & 3) - 1 : 0;
            uop_pc = SEQ_EA_EXT1_IND[bd_i][outer_i];
            break;
        }
        const u32 sz = u.a;
        const u32 ea = state.op[0].addr;
        if ((ea & 1) && sz != 1 && cpu_policy::strict_data_alignment) {
            exc_policy::enter_address_error(*this, ea, 0, false, 0, 2 * fault_imm_words());
            break;
        }
        if constexpr (cpukind >= M68K_M68020) {
            if ((ea & 1) && (sz == 4 || sz == 2)) {
                misalign_ea = ea; misalign_acc = 0; misalign_prog = 0; misalign_fc = static_cast<u8>(regs.SFC);
                state.bus_cycle.addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.FC = static_cast<u8>(regs.SFC); pins.RW = 0; pins.Addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.UDS = 0; pins.LDS = 1;
                misalign_step = (sz == 4) ? 3 : 2; misalign_is_long = (sz == 4);
                break;
            }
        }
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = static_cast<u8>(regs.SFC);
        pins.RW = 0;
        pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        if (sz == 1) { pins.UDS = (ea & 1) ? 0 : 1; pins.LDS = (ea & 1) ? 1 : 0; }
        else { pins.UDS = pins.LDS = 1; }
        break;
    }

    case UOP_MOVES_RD_LO:
        state.bus_cycle.addr = (state.op[0].addr + 2) & cpu_traits<cpukind>::address_mask;
        pins.FC = static_cast<u8>(regs.SFC);
        pins.RW = 0;
        pins.Addr = (state.op[0].addr + 2) & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1;
        break;

    case UOP_MOVES_RD_DONE: {
        const u32 reg_num = (moves_ext >> 12) & 7;
        const bool is_an = (moves_ext & 0x8000) != 0;
        const u32 sz = ins->sz;
        if (is_an) set_ar(reg_num, state.op[0].val, sz); else set_dr(reg_num, state.op[0].val, sz);
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_MOVES_WR_SETUP: {
        const u32 sz = u.a;
        const u32 reg = ins->ea[0].reg;
        const auto kind = ins->ea[0].kind;
        const u32 adj = (sz == 1 && reg == 7) ? 2 : sz;
        const u32 reg_num = (moves_ext >> 12) & 7;
        const bool is_an = (moves_ext & 0x8000) != 0;
        const u32 ea = (kind == AM_address_register_indirect_with_predecrement) ? regs.A[reg] - adj : regs.A[reg];
        if (kind == AM_address_register_indirect_with_predecrement) regs.A[reg] = ea;
        else if (kind == AM_address_register_indirect_with_postincrement) regs.A[reg] += adj;
        const u32 src = is_an ? get_ar(reg_num, sz) : get_dr(reg_num, sz);
        state.op[0].addr = ea;
        state.op[1].addr = ea;
        state.instruction.result = src;
        if constexpr (cpukind >= M68K_M68020) {
            if ((ea & 1) && (sz == 4 || sz == 2)) {
                misalign_ea = ea; misalign_acc = src; misalign_prog = 0; misalign_fc = static_cast<u8>(regs.DFC);
                state.bus_cycle.addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.FC = static_cast<u8>(regs.DFC); pins.RW = 1; pins.Addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.UDS = 0; pins.LDS = 1;
                if (sz == 4) { misalign_step = 3; misalign_is_long = 1; misalign_skip = 4; pins.D = static_cast<u16>((src >> 24) & 0xFF); }
                else { misalign_step = 2; misalign_is_long = 0; pins.D = static_cast<u16>((src >> 8) & 0xFF); }
                break;
            }
        }
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = static_cast<u8>(regs.DFC);
        pins.RW = 1;
        pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        if (sz == 1) { pins.UDS = (ea & 1) ? 0 : 1; pins.LDS = (ea & 1) ? 1 : 0; pins.D = static_cast<u16>((src & 0xFF) * 0x0101u); }
        else if (sz == 4) { pins.UDS = pins.LDS = 1; pins.D = static_cast<u16>(src >> 16); }
        else { pins.UDS = pins.LDS = 1; pins.D = static_cast<u16>(src); }
        break;
    }

    case UOP_MOVES_WR_AT: {
        if (ea_ext1_need_bd_fetch) {
            ea_ext1_need_bd_fetch = false;
            ea_ext1_bd_return_pc = uop_pc - 1;
            uop_pc = (ea_ext1_bdsize == 3) ? SEQ_EA_EXT1_BD_LONG : SEQ_EA_EXT1_BD_WORD;
            break;
        }
        if (ea_ext1_need_indirect) {
            ea_ext1_need_indirect = false;
            ea_ext1_indirect_return_pc = uop_pc - 1;
            const u32 bd_i = ea_ext1_bdsize >= 2 ? ea_ext1_bdsize - 1 : 0;
            const u32 outer_i = (ea_ext1_iis & 3) ? (ea_ext1_iis & 3) - 1 : 0;
            uop_pc = SEQ_EA_EXT1_IND[bd_i][outer_i];
            break;
        }
        const u32 sz = u.a;
        const u32 reg_num = (moves_ext >> 12) & 7;
        const bool is_an = (moves_ext & 0x8000) != 0;
        const u32 src = is_an ? get_ar(reg_num, sz) : get_dr(reg_num, sz);
        const u32 ea = state.op[0].addr;
        state.instruction.result = src;
        state.op[1].addr = ea;
        if ((ea & 1) && sz != 1 && cpu_policy::strict_data_alignment) {
            exc_policy::enter_address_error(*this, ea, 1, false, 0, 2 * fault_imm_words());
            break;
        }
        // 68020+ misaligned MOVES write, odd EA: DFC as the FC; MOVES writes go to the alternate
        // address space.
        if constexpr (cpukind >= M68K_M68020) {
            if ((ea & 1) && (sz == 4 || sz == 2)) {
                misalign_ea = ea; misalign_acc = src; misalign_prog = 0; misalign_fc = static_cast<u8>(regs.DFC);
                state.bus_cycle.addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.FC = static_cast<u8>(regs.DFC); pins.RW = 1; pins.Addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.UDS = 0; pins.LDS = 1;
                if (sz == 4) { misalign_step = 3; misalign_is_long = 1; misalign_skip = 4; pins.D = static_cast<u16>((src >> 24) & 0xFF); }
                else { misalign_step = 2; misalign_is_long = 0; pins.D = static_cast<u16>((src >> 8) & 0xFF); }
                break;
            }
        }
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = static_cast<u8>(regs.DFC);
        pins.RW = 1;
        pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        if (sz == 1) { pins.UDS = (ea & 1) ? 0 : 1; pins.LDS = (ea & 1) ? 1 : 0; pins.D = static_cast<u16>((src & 0xFF) * 0x0101u); }
        else if (sz == 4) { pins.UDS = pins.LDS = 1; pins.D = static_cast<u16>(src >> 16); }
        else { pins.UDS = pins.LDS = 1; pins.D = static_cast<u16>(src); }
        break;
    }

    case UOP_MOVES_WR_LO:
        state.bus_cycle.addr = (state.op[1].addr + 2) & cpu_traits<cpukind>::address_mask;
        pins.FC = static_cast<u8>(regs.DFC);
        pins.RW = 1;
        pins.Addr = (state.op[1].addr + 2) & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1;
        pins.D = static_cast<u16>(state.instruction.result);
        break;

    case UOP_RTE010_FORMAT:
        state.op[0].addr = regs.A[7];
        regs.A[7] += 8;
        if ((state.op[0].addr & 1) && cpu_policy::strict_data_alignment) { exc_policy::enter_address_error(*this, state.op[0].addr, 0, false); break; }
        state.bus_cycle.addr = state.op[0].addr & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 0; pins.Addr = state.op[0].addr & cpu_traits<cpukind>::address_mask; pins.UDS = pins.LDS = 1;
        break;

    // Frame layout: +0=SR, +2=PC_HI, +4=PC_LO, +6=FORMAT.
    case UOP_RTE010_SR:
        state.instruction.temp = pins.D & 0xFFFF;
        state.bus_cycle.addr = (state.op[0].addr + 2) & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 0; pins.Addr = (state.op[0].addr + 2) & cpu_traits<cpukind>::address_mask; pins.UDS = pins.LDS = 1;
        break;

    case UOP_RTE010_SETSR:
        state.op[1].val = (pins.D & 0xFFFF) << 16;
        state.bus_cycle.addr = (state.op[0].addr + 4) & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 0; pins.Addr = (state.op[0].addr + 4) & cpu_traits<cpukind>::address_mask; pins.UDS = pins.LDS = 1;
        break;

    case UOP_RTE010_PCHI:
        state.op[1].val |= pins.D & 0xFFFF;
        state.bus_cycle.addr = (state.op[0].addr + 6) & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 0; pins.Addr = (state.op[0].addr + 6) & cpu_traits<cpukind>::address_mask; pins.UDS = pins.LDS = 1;
        break;

    // FORMAT word: 0 = 8 bytes, 1 = throwaway: restore SR, run the WHOLE RTE again on the next
    // frame; 2 = 12 bytes, 7 = 60 bytes, the 68040 access-fault frame. Anything else: format
    // error, vector 14.
    case UOP_RTE010_END: {
        const u32 format = (pins.D >> 12) & 0xF;
        pins.DTACK = pins.VPA = pins.VMA = 0; pins.AS = 0; pins.LDS = pins.UDS = 0;
        if (format == 1) {
            set_SR(state.instruction.temp, 1);
            uop_pc = SEQ_RTE010;
            break;
        }
        if (format == 2) regs.A[7] += 4;
        else if (format == 7) regs.A[7] += 52;
        else if (format != 0) {
            regs.A[7] -= 8;
            exception_policy<cpukind>::enter_simple_trap(*this, 14, 4, regs.PC);
            break;
        }
        regs.PC = state.op[1].val;
        regs.IPC = regs.PC;
        set_SR(state.instruction.temp, 1);
        if (regs.PC & 1) { exc_policy::enter_address_error(*this, regs.PC, 0, true); break; }
        pf_count = 2;
        pf0_pins();
        break;
    }

    // The 68010 validates a stack frame's FORMAT word, frame offset +6, BEFORE committing to the
    // pop: it reads that word first, so an unrecognized frame raises a format error, vector 14,
    // with SR/PC never read and the frame left in place.
    case UOP_RTE10_PEEK:
        state.op[0].addr = regs.A[7];
        if ((state.op[0].addr & 1) && cpu_policy::strict_data_alignment) { exc_policy::enter_address_error(*this, state.op[0].addr, 0, false); break; }
        state.bus_cycle.addr = (state.op[0].addr + 6) & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 0; pins.Addr = (state.op[0].addr + 6) & cpu_traits<cpukind>::address_mask; pins.UDS = pins.LDS = 1;
        break;

    case UOP_RTE10_DISP: {
        // The recognized frame formats are generation-specific: 68010 knows only $0 (4-word) and
        // $8 (29-word); 020/040 add $1 (throwaway), $2 (6-word trap), $7 (30-word 040 access
        // error), $A (16-word) and $B (46-word) bus-fault frames. An unrecognized nibble is a
        // format error taken with the frame untouched: A7 unchanged, no further reads.
        const u32 format = (pins.D >> 12) & 0xF;
        pins.DTACK = pins.VPA = pins.VMA = 0; pins.AS = 0; pins.LDS = pins.UDS = 0;
        u32 fsize = 0; bool valid = false;
        if constexpr (cpukind == M68K_M68010) {
            if (format == 0) { fsize = 8; valid = true; }
            else if (format == 8) { fsize = 58; valid = true; }
        } else {
            switch (format) {
                case 0x0: fsize = 8;  valid = true; break;
                case 0x1: fsize = 8;  valid = true; break; // throwaway
                case 0x2: fsize = 12; valid = true; break;
                case 0x7: fsize = 60; valid = true; break;
                case 0xa: fsize = 32; valid = true; break;
                case 0xb: fsize = 92; valid = true; break;
                default: break;
            }
        }
        if (!valid) {
            exception_policy<cpukind>::enter_simple_trap(*this, 14, 4, regs.PC);
            break;
        }
        state.op[1].addr = format;
        regs.A[7] = state.op[0].addr + fsize;
        state.bus_cycle.addr = state.op[0].addr & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 0; pins.Addr = state.op[0].addr & cpu_traits<cpukind>::address_mask; pins.UDS = pins.LDS = 1;
        break;
    }

    case UOP_RTE10_RDSR:
        // A format-$1 throwaway frame, 020/040, restores SR and immediately re-runs RTE on the
        // next frame; no PC is read.
        if constexpr (cpukind >= M68K_M68020) {
            if (state.op[1].addr == 1) {
                set_SR(pins.D & 0xFFFF, 1);
                uop_pc = SEQ_RTE010;
                pins.DTACK = pins.VPA = pins.VMA = 0; pins.AS = 0; pins.LDS = pins.UDS = 0;
                break;
            }
        }
        state.instruction.temp = pins.D & 0xFFFF;
        state.bus_cycle.addr = (state.op[0].addr + 2) & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 0; pins.Addr = (state.op[0].addr + 2) & cpu_traits<cpukind>::address_mask; pins.UDS = pins.LDS = 1;
        break;

    case UOP_RTE10_RDPCHI:
        state.op[1].val = (pins.D & 0xFFFF) << 16;
        state.bus_cycle.addr = (state.op[0].addr + 4) & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 0; pins.Addr = (state.op[0].addr + 4) & cpu_traits<cpukind>::address_mask; pins.UDS = pins.LDS = 1;
        break;

    case UOP_RTE10_FIN:
        state.op[1].val |= pins.D & 0xFFFF;
        pins.DTACK = pins.VPA = pins.VMA = 0; pins.AS = 0; pins.LDS = pins.UDS = 0;
        regs.PC = state.op[1].val;
        regs.IPC = regs.PC;
        set_SR(state.instruction.temp, 1);
        if (regs.PC & 1) { exc_policy::enter_address_error(*this, regs.PC, 0, true); break; }
        pf_count = 2;
        pf0_pins();
        break;

    // 68020+ TRAPcc
