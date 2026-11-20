    case UOP_CHK_REFILL_SETUP: {
        // ext-EA CHK consumed one fewer stream word than CHK.L #imm
        const u32 addr = (regs.PC - (chk_refill_ext1 ? 2u : 4u)) & cpu_traits<cpukind>::address_mask;
        state.bus_cycle.addr = addr;
        pins.FC = MAKE_FC(1);
        pins.RW = 0;
        pins.Addr = addr;
        pins.UDS = pins.LDS = 1;
        break;
    }

    case UOP_CHK_REFILL_END:
        pins.DTACK = pins.VPA = pins.VMA = 0; pins.AS = 0; pins.LDS = pins.UDS = 0;
        break;

    case UOP_CHK_TRAP_ENTER:
        uop_pc = LEGACY_SEQ;
        exc_policy::enter_chk_trap(*this, chk_trap_pending_waits, chk_refill_ext1, last_decode_pc);
        chk_refill_ext1 = 0;
        break;

    case UOP_CHK2CMP2_REFILL_SETUP:
        prefetch_stage_program_fetch();
        break;

    case UOP_CHK2CMP2_TRAP_ENTER:
        uop_pc = LEGACY_SEQ;
        exc_policy::enter_chk2_cmp2_trap(*this);
        break;

    case UOP_JSR_ODD_FAULT:
        // Return address already pushed; the fetch address error frame lands below the pushed return PC.
        exc_policy::enter_address_error(*this, regs.PC, 0, true);
        break;

    case UOP_REDIRECT_REFILL_SETUP: {
        const u32 addr = redirect_refill_addr & cpu_traits<cpukind>::address_mask;
        state.bus_cycle.addr = addr;
        pins.FC = MAKE_FC(1);
        pins.RW = 0;
        pins.Addr = addr;
        pins.UDS = pins.LDS = 1;
        break;
    }

    case UOP_REDIRECT_FAULT:
        exc_policy::enter_address_error(*this, regs.PC, 0, true);
        break;

    case UOP_MOVE16_SETUP: {
        const u32 form = u.a;
        const u32 an = ins->ea[0].reg;
        if (form == 4) {
            const u32 ext = regs.IRC & 0xFFFF;
            const u32 ay = (ext >> 12) & 7;
            move16_src = regs.A[an] & ~15u;
            move16_dst = regs.A[ay] & ~15u;
            if (an != ay) regs.A[an] += 16;
            regs.A[ay] += 16;
            prefetch_stage_program_fetch();
        } else {
            const u32 an_line = regs.A[an] & ~15u;
            const u32 abs_line = state.op[0].addr & ~15u;
            const bool src_is_an = (form == 0) || (form == 2);
            move16_src = src_is_an ? an_line : abs_line;
            move16_dst = src_is_an ? abs_line : an_line;
            if (form == 0 || form == 1) regs.A[an] += 16;
        }
        break;
    }

    case UOP_MOVE16_RD_AT: {
        const u32 addr = move16_src + u.a * 2u;
        state.bus_cycle.addr = addr & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0);
        pins.RW = 0;
        pins.Addr = addr & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1;
        break;
    }

    case UOP_MOVE16_RD_CAP:
        move16_buf[u.a] = pins.D & 0xFFFF;
        pins.DTACK = pins.VPA = pins.VMA = 0; pins.AS = 0; pins.LDS = pins.UDS = 0;
        break;

    case UOP_MOVE16_WR_AT: {
        const u32 addr = move16_dst + u.a * 2u;
        state.bus_cycle.addr = addr & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0);
        pins.RW = 1;
        pins.Addr = addr & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1;
        pins.D = move16_buf[u.a];
        break;
    }
