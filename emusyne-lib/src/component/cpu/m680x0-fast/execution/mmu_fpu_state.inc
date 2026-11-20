    case UOP_PFLUSH:
        if (!regs.SR.S) { exception_policy<cpukind>::enter_privilege_violation(*this); break; }
        mmu_op_pflush(ins->opcode, regs.A[ins->opcode & 7]);
        prefetch_stage_program_fetch();
        break;

    case UOP_PTEST:
        if (!regs.SR.S) { exception_policy<cpukind>::enter_privilege_violation(*this); break; }
        mmu_op_ptest(regs.A[ins->opcode & 7], u.a != 0);
        prefetch_stage_program_fetch();
        break;

    case UOP_FSAVE_SETUP: {
        // FSAVE writes the 28-byte 68881 IDLE frame, or a single NULL longword.
        const u32 reg = ins->opcode & 7;
        if (fpu_just_reset) {
            if (u.a == 0) { state.op[0].addr = regs.A[reg]; regs.A[reg] += 4; }
            else { regs.A[reg] -= 4; state.op[0].addr = regs.A[reg]; }
            uop_pc += u.c;
        } else {
            if (u.a == 0) { state.op[0].addr = regs.A[reg]; regs.A[reg] += 28; }
            else { regs.A[reg] -= 28; state.op[0].addr = regs.A[reg]; }
        }
        break;
    }

    case UOP_FSAVE_WW: {
        const u32 addr = state.op[0].addr + u.a * 2;
        state.bus_cycle.addr = addr & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0);
        pins.RW = 1;
        pins.Addr = addr & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1;
        pins.D = (u.b == 1) ? 0x1F18 : (u.b == 2) ? 0x7000 : 0x0000;
        break;
    }

    case UOP_FRESTORE_SETUP: {
        const u32 reg = ins->opcode & 7;
        state.op[0].addr = regs.A[reg];
        if (u.a) regs.A[reg] += 4; // (An)+
        break;
    }

    // FRESTORE: the fetched longword's top byte selects NULL, 0 -> FPU reset: FP0-7 = NaN,
    // control regs = 0, vs a real frame, whose 2nd byte gives the size to skip past for (An)+:
    // IDLE 0x18 -> +24, UNIMP 0x38 -> +56, BUSY 0xb4 -> +180. (An) leaves the register alone
    // either way.
    case UOP_FRESTORE_APPLY: {
        const u32 temp = state.op[0].val;
        if (temp & 0xFF000000) {
            fpu_just_reset = false;
            if (u.a) {
                const u32 frame_type = (temp >> 16) & 0xFF;
                const u32 reg = ins->opcode & 7;
                if (frame_type == 0x18) regs.A[reg] += 6 * 4;
                else if (frame_type == 0x38) regs.A[reg] += 14 * 4;
                else if (frame_type == 0xB4) regs.A[reg] += 45 * 4;
            }
        } else {
            FPCR = FPSR = FPIAR = 0;
            for (u32 i = 0; i < 8; i++) { FP[i].high = 0x7FFF; FP[i].low = 0xFFFFFFFFFFFFFFFFull; }
            fpu_just_reset = true;
        }
        if constexpr (cpu_traits<cpukind>::table_timing) pending_cycle_charge += 7;
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_REFILL_REWIND_DONE:
        prefetch_stage_program_fetch();
        uop_pc = ea_ext1_bd_return_pc;
        break;

    case UOP_FPGEN_A7_FIX:
        if (ins->ea[0].reg == 7 &&
            ins->ea[0].kind == M68x::AM_address_register_indirect_with_postincrement)
            regs.A[7] -= 1;
        break;

    case UOP_FPGEN_WR_LO: {
        const u32 ea = state.op[0].addr + 2;
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0);
        pins.RW = 1;
        pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1;
        pins.D = static_cast<u16>(state.instruction.result);
        break;
    }
