    case UOP_CAS_FETCH_EXT:
        moves_ext = regs.IRC & 0xFFFF;
        prefetch_stage_program_fetch();
        break;

    // CMP is Dc vs ea. On mismatch, Dc<-ea, no bus write; on match, Du->ea.
    case UOP_CAS_COMPARE: {
        const u32 dc_reg = moves_ext & 7;
        const u32 ea = state.op[0].val;
        const u32 dc = get_dr(dc_reg, ins->sz);
        CMP(dc, ea, ins->sz);
        if (!regs.SR.Z) {
            set_dr(dc_reg, ea, ins->sz);
            uop_pc += u.b;
        } else {
            const u32 du_reg = (moves_ext >> 6) & 7;
            state.instruction.result = get_dr(du_reg, ins->sz);
            if constexpr (cpu_traits<cpukind>::table_timing) pending_cycle_charge += 3;
        }
        prefetch_stage_program_fetch();
        break;
    }

    // 68020+ PACK/UNPK register form, Dx,Dy,#adj. #adj is already sitting in IRC, normal 68k
    // prefetch pipelining, so consuming it costs no bus cycle of its own.
    case UOP_PACK_FETCH_EXT:
        state.instruction.temp = regs.IRC & 0xFFFF;
        prefetch_stage_program_fetch();
        break;

    // PACK Dx,Dy,#adj: low word of Dx + #adj, 16-bit, wraps; then the low nibble of each
    // resulting byte packs into one BCD byte written to Dy's low byte.
    case UOP_PACK_REG_COMPUTE: {
        const u32 src = get_dr(ins->ea[0].reg, 2);
        const u32 summed = (src + state.instruction.temp) & 0xFFFF;
        const u32 packed = ((summed >> 8) & 0xF) << 4 | (summed & 0xF);
        state.instruction.result = packed;
        prefetch_stage_program_fetch();
        break;
    }

    // UNPK Dx,Dy,#adj: Dx's low byte splits into 2 nibbles forming a word, + #adj, 16-bit,
    // wraps, written whole to Dy's low word.
    case UOP_UNPK_REG_COMPUTE: {
        const u32 src = get_dr(ins->ea[0].reg, 1) & 0xFF;
        const u32 word = ((src >> 4) & 0xF) << 8 | (src & 0xF);
        state.instruction.result = (word + state.instruction.temp) & 0xFFFF;
        prefetch_stage_program_fetch();
        break;
    }

    // 68020+ PACK/UNPK memory form, -(Ax),-(Ay). Built from independent BYTE bus accesses, never
    // a combined word access: each access predecrements its own address register by 1, or by 2
    // if that register is A7; applies per-byte-access, so a 2-byte side on A7 nets -4, not -2.
    //
    // PACK: reads 2 bytes from -(Ax) (first read -> hi byte, second read -> lo byte of the
    // internal word), adds #adj, packs the low nibble of each resulting byte into 1 output
    // byte, written to -(Ay).
    case UOP_PACK_M_RD_HI: {
        const u32 reg = ins->ea[0].reg;
        const u32 adj = (reg == 7) ? 2 : 1;
        const u32 ea = regs.A[reg] - adj;
        regs.A[reg] = ea;
        state.op[0].addr = ea;
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 0; pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        pins.UDS = (ea & 1) ? 0 : 1; pins.LDS = (ea & 1) ? 1 : 0;
        break;
    }

    case UOP_PACK_M_RD_LO: {
        // capture the hi byte just read, then set up the second (lo) byte read.
        state.instruction.temp = (state.op[0].addr & 1) ? (pins.D & 0xFF) : ((pins.D >> 8) & 0xFF);
        pins.DTACK = pins.VPA = pins.VMA = 0; pins.AS = 0; pins.UDS = pins.LDS = 0;
        const u32 reg = ins->ea[0].reg;
        const u32 adj = (reg == 7) ? 2 : 1;
        const u32 ea = regs.A[reg] - adj;
        regs.A[reg] = ea;
        state.op[0].addr = ea;
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 0; pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        pins.UDS = (ea & 1) ? 0 : 1; pins.LDS = (ea & 1) ? 1 : 0;
        break;
    }

    case UOP_PACK_M_WRITE: {
        const u32 second = (state.op[0].addr & 1) ? (pins.D & 0xFF) : ((pins.D >> 8) & 0xFF);
        pins.DTACK = pins.VPA = pins.VMA = 0; pins.AS = 0; pins.UDS = pins.LDS = 0;
        const u32 first = state.instruction.temp;
        // The FIRST byte read, higher predec address, is the LOW byte of the internal word, the
        // SECOND is the high byte.
        const u32 word = (second << 8) | first;
        const u32 adj = regs.IRC & 0xFFFF;
        const u32 summed = (word + adj) & 0xFFFF;
        const u32 packed = ((summed >> 8) & 0xF) << 4 | (summed & 0xF);
        const u32 dreg = ins->ea[1].reg;
        const u32 dadj = (dreg == 7) ? 2 : 1;
        const u32 dea = regs.A[dreg] - dadj;
        regs.A[dreg] = dea;
        state.op[1].addr = dea;
        state.bus_cycle.addr = dea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 1; pins.Addr = dea & cpu_traits<cpukind>::address_mask;
        pins.UDS = (dea & 1) ? 0 : 1; pins.LDS = (dea & 1) ? 1 : 0;
        pins.D = static_cast<u16>(packed * 0x0101u);
        break;
    }

    // UNPK: reads 1 byte from -(Ax), splits into 2 nibbles forming a word, adds #adj,
    // writes the hi byte first (to the not-yet-final address) then the lo byte (to the
    // final, lower address) -- i.e. stored byte-swapped relative to a normal MOVE.W.
    case UOP_UNPK_M_RD: {
        const u32 reg = ins->ea[0].reg;
        const u32 adj = (reg == 7) ? 2 : 1;
        const u32 ea = regs.A[reg] - adj;
        regs.A[reg] = ea;
        state.op[0].addr = ea;
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 0; pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        pins.UDS = (ea & 1) ? 0 : 1; pins.LDS = (ea & 1) ? 1 : 0;
        break;
    }

    case UOP_UNPK_M_WRITE_HI: {
        const u32 src = (state.op[0].addr & 1) ? (pins.D & 0xFF) : ((pins.D >> 8) & 0xFF);
        pins.DTACK = pins.VPA = pins.VMA = 0; pins.AS = 0; pins.UDS = pins.LDS = 0;
        const u32 word = ((src >> 4) & 0xF) << 8 | (src & 0xF);
        const u32 adj = regs.IRC & 0xFFFF;
        const u32 res = (word + adj) & 0xFFFF;
        state.instruction.temp = res;
        const u32 dreg = ins->ea[1].reg;
        const u32 dadj = (dreg == 7) ? 2 : 1;
        const u32 dea = regs.A[dreg] - dadj;
        regs.A[dreg] = dea;
        state.op[1].addr = dea;
        state.bus_cycle.addr = dea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 1; pins.Addr = dea & cpu_traits<cpukind>::address_mask;
        pins.UDS = (dea & 1) ? 0 : 1; pins.LDS = (dea & 1) ? 1 : 0;
        // The LOW byte lands at the higher address. First write = low byte.
        const u32 lob = res & 0xFF;
        pins.D = static_cast<u16>(lob * 0x0101u);
        break;
    }

    case UOP_UNPK_M_WRITE_LO: {
        pins.DTACK = pins.VPA = pins.VMA = 0; pins.AS = 0; pins.UDS = pins.LDS = 0;
        const u32 res = state.instruction.temp;
        const u32 dreg = ins->ea[1].reg;
        const u32 dadj = (dreg == 7) ? 2 : 1;
        const u32 dea = regs.A[dreg] - dadj;
        regs.A[dreg] = dea;
        state.op[1].addr = dea;
        state.bus_cycle.addr = dea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 1; pins.Addr = dea & cpu_traits<cpukind>::address_mask;
        pins.UDS = (dea & 1) ? 0 : 1; pins.LDS = (dea & 1) ? 1 : 0;
        // Second write = high byte, lands at the lower predec address.
        const u32 hib = (res >> 8) & 0xFF;
        pins.D = static_cast<u16>(hib * 0x0101u);
        break;
    }

    case UOP_CALLM_SKIP_ARGCOUNT:
        prefetch_advance_consumed_word();
        break;
