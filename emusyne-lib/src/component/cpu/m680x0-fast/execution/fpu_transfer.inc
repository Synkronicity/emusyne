    case UOP_FPGEN_RD_CAP_W:
        fp_mem_words[u.a] = pins.D & 0xFFFF;
        pins.DTACK = pins.VPA = pins.VMA = 0; pins.AS = 0; pins.LDS = pins.UDS = 0;
        break;

    case UOP_FPGEN_RD_CAP_HI:
        fp_mem_words[u.a] = static_cast<u32>(pins.D) << 16;
        pins.DTACK = pins.VPA = pins.VMA = 0; pins.AS = 0; pins.LDS = pins.UDS = 0;
        break;

    case UOP_FPGEN_RD_CAP_LO:
        fp_mem_words[u.a] |= pins.D & 0xFFFF;
        pins.DTACK = pins.VPA = pins.VMA = 0; pins.AS = 0; pins.LDS = pins.UDS = 0;
        break;

    case UOP_FPGEN_WR_EA_SETUP: {
        const u32 sz = u.a;
        const u32 reg = ins->ea[0].reg;
        const auto kind = ins->ea[0].kind;
        const u32 ea = (kind == M68x::AM_address_register_indirect_with_predecrement)
                           ? regs.A[reg] - sz : regs.A[reg];
        if (kind == M68x::AM_address_register_indirect_with_predecrement) regs.A[reg] = ea;
        else if (kind == M68x::AM_address_register_indirect_with_postincrement) regs.A[reg] += sz;
        state.op[0].addr = ea;
        break;
    }

    case UOP_FPGEN_WR_PREP:
        if (!fpgen_prepare_write(u.a)) uop_pc = SEQ_FPGEN_EXEC;
        break;

    case UOP_FPGEN_WR_AT: {
        if (ea_ext1_need_bd_fetch) {
            ea_ext1_need_bd_fetch = false;
            ea_ext1_bd_return_pc = uop_pc - 1;
            if (ea_ext1_shift_pending) {
                ea_ext1_shift_pending = false;
                ea_ext1_preshift_target = (ea_ext1_bdsize == 3) ? SEQ_EA_EXT1_BD_LONG_DEFERRED : SEQ_EA_EXT1_BD_WORD_DEFERRED;
                uop_pc = SEQ_EA_EXT1_PRESHIFT;
            } else {
                uop_pc = (ea_ext1_bdsize == 3) ? SEQ_EA_EXT1_BD_LONG : SEQ_EA_EXT1_BD_WORD;
            }
            break;
        }
        if (ea_ext1_need_indirect) {
            ea_ext1_need_indirect = false;
            ea_ext1_indirect_return_pc = uop_pc - 1;
            const u32 bd_i = ea_ext1_bdsize >= 2 ? ea_ext1_bdsize - 1 : 0;
            const u32 outer_i = (ea_ext1_iis & 3) ? (ea_ext1_iis & 3) - 1 : 0;
            if (ea_ext1_shift_pending && (bd_i != 0 || outer_i != 0)) {
                ea_ext1_shift_pending = false;
                ea_ext1_preshift_target = SEQ_EA_EXT1_IND_DEFERRED[bd_i][outer_i];
                uop_pc = SEQ_EA_EXT1_PRESHIFT;
            } else {
                uop_pc = SEQ_EA_EXT1_IND[bd_i][outer_i];
            }
            break;
        }
        const u32 sz = u.a;
        const u32 ea = state.op[0].addr;
        if ((ea & 1) && sz != 1 && cpu_policy::strict_data_alignment) {
            exc_policy::enter_address_error(*this, ea, 1, false);
            break;
        }
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0);
        pins.RW = 1;
        pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        if (sz == 1) {
            pins.UDS = (ea & 1) ? 0 : 1;
            pins.LDS = (ea & 1) ? 1 : 0;
            pins.D = static_cast<u16>((state.instruction.result & 0xFF) * 0x0101u);
        } else if (sz == 4) {
            pins.UDS = pins.LDS = 1;
            pins.D = static_cast<u16>(state.instruction.result >> 16);
        } else {
            pins.UDS = pins.LDS = 1;
            pins.D = static_cast<u16>(state.instruction.result);
        }
        break;
    }

    case UOP_FPGEN_WIDE_PREP:
        if (ea_ext1_need_bd_fetch) {
            ea_ext1_need_bd_fetch = false;
            ea_ext1_bd_return_pc = uop_pc - 1;
            if (ea_ext1_shift_pending) {
                ea_ext1_shift_pending = false;
                ea_ext1_preshift_target = (ea_ext1_bdsize == 3) ? SEQ_EA_EXT1_BD_LONG_DEFERRED : SEQ_EA_EXT1_BD_WORD_DEFERRED;
                uop_pc = SEQ_EA_EXT1_PRESHIFT;
            } else {
                uop_pc = (ea_ext1_bdsize == 3) ? SEQ_EA_EXT1_BD_LONG : SEQ_EA_EXT1_BD_WORD;
            }
            break;
        }
        if (ea_ext1_need_indirect) {
            ea_ext1_need_indirect = false;
            ea_ext1_indirect_return_pc = uop_pc - 1;
            const u32 bd_i = ea_ext1_bdsize >= 2 ? ea_ext1_bdsize - 1 : 0;
            const u32 outer_i = (ea_ext1_iis & 3) ? (ea_ext1_iis & 3) - 1 : 0;
            if (ea_ext1_shift_pending && (bd_i != 0 || outer_i != 0)) {
                ea_ext1_shift_pending = false;
                ea_ext1_preshift_target = SEQ_EA_EXT1_IND_DEFERRED[bd_i][outer_i];
                uop_pc = SEQ_EA_EXT1_PRESHIFT;
            } else {
                uop_pc = SEQ_EA_EXT1_IND[bd_i][outer_i];
            }
            break;
        }
        fpgen_prepare_wide_write();
        break;

    case UOP_FPGEN_WW_AT: {
        const u32 addr = state.op[0].addr + u.a;
        const u32 w = fp_mem_words[u.b >> 1];
        state.bus_cycle.addr = addr & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0);
        pins.RW = 1;
        pins.Addr = addr & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1;
        pins.D = static_cast<u16>((u.b & 1) ? (w & 0xFFFF) : (w >> 16));
        break;
    }

    case UOP_FPGEN_FPE_INIT:
        state.op[1].val = moves_ext & 0xFF;
        state.op[1].addr = 0;
        state.instruction.temp2 = 0;
        break;

    case UOP_FPGEN_FPE_STEP: {
        if (ea_ext1_need_bd_fetch) {
            ea_ext1_need_bd_fetch = false;
            ea_ext1_bd_return_pc = uop_pc - 1;
            if (ea_ext1_shift_pending) {
                ea_ext1_shift_pending = false;
                ea_ext1_preshift_target = (ea_ext1_bdsize == 3) ? SEQ_EA_EXT1_BD_LONG_DEFERRED : SEQ_EA_EXT1_BD_WORD_DEFERRED;
                uop_pc = SEQ_EA_EXT1_PRESHIFT;
            } else {
                uop_pc = (ea_ext1_bdsize == 3) ? SEQ_EA_EXT1_BD_LONG : SEQ_EA_EXT1_BD_WORD;
            }
            break;
        }
        if (ea_ext1_need_indirect) {
            ea_ext1_need_indirect = false;
            ea_ext1_indirect_return_pc = uop_pc - 1;
            const u32 bd_i = ea_ext1_bdsize >= 2 ? ea_ext1_bdsize - 1 : 0;
            const u32 outer_i = (ea_ext1_iis & 3) ? (ea_ext1_iis & 3) - 1 : 0;
            if (ea_ext1_shift_pending && (bd_i != 0 || outer_i != 0)) {
                ea_ext1_shift_pending = false;
                ea_ext1_preshift_target = SEQ_EA_EXT1_IND_DEFERRED[bd_i][outer_i];
                uop_pc = SEQ_EA_EXT1_PRESHIFT;
            } else {
                uop_pc = SEQ_EA_EXT1_IND[bd_i][outer_i];
            }
            break;
        }
        u32 mask = state.op[1].val, pos = state.op[1].addr;
        while (pos < 8 && !(mask & (1u << pos))) pos++;
        if (pos >= 8) { uop_pc += u.c; break; }
        state.op[1].addr = pos + 1;
        // Static list mode 0 (predec) maps bit i -> FP[i]; mode 2 maps bit i -> FP[7-i].
        const u32 mode = (moves_ext >> 11) & 3;
        const u32 fpreg = (mode == 0) ? pos : 7 - pos;
        state.instruction.temp = fpreg;
        const u32 areg = ins->ea[0].reg;
        switch (u.a) {
            case 0: state.op[0].addr = regs.A[areg]; break;
            case 1: state.op[0].addr = regs.A[areg]; regs.A[areg] += 12; break;
            case 2: regs.A[areg] -= 12; state.op[0].addr = regs.A[areg]; break;
            case 3:
                if (state.instruction.temp2) state.op[0].addr += 12;
                state.instruction.temp2 = 1;
                break;
            case 4: state.op[0].addr = regs.PC; regs.PC += 12; break;
            default: break;
        }
        if (u.b) {
            const fx80 v = FP[fpreg];
            fp_mem_words[0] = static_cast<u32>(v.high) << 16;
            fp_mem_words[1] = static_cast<u32>(v.low >> 32);
            fp_mem_words[2] = static_cast<u32>(v.low);
        }
        if constexpr (cpu_traits<cpukind>::table_timing) pending_cycle_charge += 2;
        break;
    }

    case UOP_FPGEN_FPE_LOAD: {
        fx80 v;
        v.high = static_cast<u16>(fp_mem_words[0] & 0xFFFF);
        v.low = (static_cast<u64>(fp_mem_words[1]) << 32) | fp_mem_words[2];
        FP[state.instruction.temp] = v;
        if (u.a) uop_pc -= u.a;
        break;
    }

    case UOP_FPGEN_FPE_AGAIN:
        uop_pc -= u.a;
        break;
