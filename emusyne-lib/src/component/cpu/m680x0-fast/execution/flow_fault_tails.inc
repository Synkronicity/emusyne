    case UOP_JMP_ABSL_GO_PF0:
        state.op[0].addr |= (state.bus_cycle.data & 0xFFFF);
        regs.PC = state.op[0].addr;
        regs.IPC = regs.PC;
        if (regs.PC & 1) {
            if constexpr (cpukind >= M68K_M68010) { redirect_refill_addr = last_decode_pc + 6; uop_pc = SEQ_REDIRECT_ODD_REFILL; }
            else exc_policy::enter_address_error(*this, regs.PC, 0, true);
            break;
        }
        pf_count = 2;
        pf0_pins();
        break;

    case UOP_DBCC_FALL_PF0:
        regs.PC = state.op[0].val;
        regs.IPC = regs.PC;
        pf_count = 2;
        pf0_pins();
        break;

    case UOP_DBCC_TAKEN_JMP:
        regs.PC = state.op[1].val;
        regs.IPC = regs.PC;
        pf_count = 2;
        pf0_pins();
        break;

    case UOP_RTE_PCLO_PF0:
        state.op[1].val |= (pins.D & 0xFFFF);
        regs.PC = state.op[1].val;
        regs.IPC = regs.PC;
        set_SR(state.instruction.temp, 1);
        if (regs.PC & 1) { exc_policy::enter_address_error(*this, regs.PC, 0, true); break; }
        pf_count = 2;
        pf0_pins();
        break;

    case UOP_JMP_AN_GO_PF0:
        regs.PC = regs.A[ins->ea[0].reg];
        regs.IPC = regs.PC;
        if (regs.PC & 1) { exc_policy::enter_address_error(*this, regs.PC, 0, true); break; }
        pf_count = 2;
        pf0_pins();
        break;

    case UOP_JSR_AN_GO_RD:
        state.instruction.result = regs.PC - 2;
        regs.PC = regs.A[ins->ea[0].reg];
        regs.IPC = regs.PC;
        if (regs.PC & 1) {
            // 010+: push the return address first, then fault.
            if constexpr (cpukind >= M68K_M68010) uop_pc = SEQ_JSR_ODD_PUSH_FAULT;
            else exc_policy::enter_address_error(*this, regs.PC, 0, true);
            break;
        }
        pf0_pins();
        break;

    case UOP_JSR_JUMP1_RD:
        regs.PC = state.op[0].val;
        regs.IPC = regs.PC;
        if (regs.PC & 1) {
            if constexpr (cpukind >= M68K_M68010) uop_pc = SEQ_JSR_ODD_PUSH_FAULT;
            else exc_policy::enter_address_error(*this, regs.PC, 0, true, 0, 2);
            break;
        }
        pf0_pins();
        break;

    case UOP_RD3_RTR:
        bus_deassert();
        regs.SR.u = static_cast<u16>((regs.SR.u & 0xFFE0) | (pins.D & 0x1F));
        break;

    case UOP_RD3_CMPM: {
        bus_deassert();
        switch (u.a) {
            case 1: state.op[0].val = (state.op[0].addr & 1) ? (pins.D & 0xFF) : ((pins.D >> 8) & 0xFF); break;
            case 2: state.op[0].val = pins.D; break;
            case 4: state.op[0].val |= (pins.D & 0xFFFF) << 16; break;
            default: state.op[0].val |= pins.D; break;
        }
        state.op[1].val = state.op[0].val;
        break;
    }

    case UOP_RD3_MOVEP: {
        bus_deassert();
        state.op[0].addr -= 8;
        const u32 ea = state.op[1].addr;
        const u32 byte = (ea & 1) ? (pins.D & 0xFF) : ((pins.D >> 8) & 0xFF);
        const u32 sh = state.op[0].addr;
        regs.D[ins->ea[1].reg] = (regs.D[ins->ea[1].reg] & ~(0xFFu << sh)) | (byte << sh);
        state.op[1].addr += 2;
        break;
    }

    case UOP_PF3_ABSL_END:
        prefetch_latch_bus_word_from_pins();
        prefetch_reload_irc_latched_word();
        break;

    case UOP_PF3_ABSL_ASM:
        prefetch_latch_bus_word_from_pins();
        state.op[0].addr |= (state.bus_cycle.data & 0xFFFF);
        prefetch_advance_consumed_word();
        break;

    case UOP_PF3_DYNDONE_WR:
        prefetch_latch_bus_word_from_pins();
        if (waits == 0) {
            set_dr(ins->ea[1].reg, state.instruction.result, ins->sz);
            prefetch_commit_latched_word();
            end_instruction<do_debug>();
        }
        break;

    case UOP_PF3_TRAPV:
        prefetch_complete_shift_from_pins();
        if (regs.SR.V) {
            // TRAPV is on all generations.
            exc_policy::enter_trapv(*this);
            break;
        }
        end_instruction<do_debug>();
        break;

    case UOP_FAULT_T0:
        pins.RW = ((exc.first_word >> 4) & 1) ^ 1;
        pins.FC = exc.first_word & 7;
        pins.Addr = exc.addr & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1;
        pins.AS = 0;
        state.bus_cycle.addr = exc.addr;
        break;
    case UOP_FAULT_AS:
        // Real 68000 hardware briefly asserts AS for the faulting access before aborting.
        if constexpr (cpukind == M68K_M68000) pins.AS = 1;
        break;
    case UOP_FAULT_T2:
        break;
    case UOP_FAULT_T3:
        bus_deassert();
        break;
    case UOP_G0_FRAME:
        exc_policy::enter_group0_frame(*this);
        break;

    // 68020+ CAS.w/CAS.l. Ext word: bits2-0=Dc compare, bits8-6=Du update.
