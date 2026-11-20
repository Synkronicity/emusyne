    case UOP_EXC_WR: {
        u32 v;
        switch (u.b) {
            case EV_PC_LO: v = exc.pc & 0xFFFF; break;
            case EV_SR: v = exc.sr; break;
            case EV_PC_HI: v = exc.pc >> 16; break;
            case EV_IR: v = exc.ir; break;
            case EV_ADDR_LO: v = exc.addr & 0xFFFF; break;
            case EV_FIRST: v = exc.first_word; break;
            // 68010+ format/vector word (format nibble 0000 -- short frame): vector<<2
            // naturally fits under 0x1000 (max legal vector 255 -> 0x3FC), so the format
            // nibble is always 0 without extra masking. Never built for 68000/68008 (no
            // instance ever assigns SEQ_EXC_G12 to a chain containing this uop there).
            case EV_FORMAT: v = (exc.format << 12) | (exc.vector << 2); break;
            // 68010 format-$8 group0 format word: MAME's m68ki_stack_frame_1000 always encodes
            // vector 2 here even for an address error, whose jump uses vector 3.
            case EV_G0FMT: v = (exc.format << 12) | (2u << 2); break;
            // 020/040 format-$B group0 SSW: constant 0x0100 for an instruction-fetch address error.
            case EV_G0SSW020: v = 0x0100; break;
            case EV_SSW: v = exc.ssw; break;
            case EV_FA_HI: v = exc.fa >> 16; break;
            case EV_FA_LO: v = exc.fa & 0xFFFF; break;
            case EV_ZERO: v = 0; break;
            default: v = exc.addr >> 16; break;
        }
        const u32 ea = exc.base + u.a;
        // Odd-SSP group0 frame: WORD field splits byte+byte, LDS byte@ea hi, UDS byte@ea+1 lo.
        if constexpr (cpukind >= M68K_M68020) {
            if (ea & 1) {
                misalign_step = 2; misalign_is_long = 0; misalign_ea = ea; misalign_acc = v; misalign_prog = 0;
                state.bus_cycle.addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.FC = MAKE_FC(0); pins.RW = 1; pins.Addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.UDS = 0; pins.LDS = 1; pins.D = static_cast<u16>((v >> 8) & 0xFF);
                break;
            }
        }
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0);
        pins.RW = 1;
        pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1;
        pins.D = static_cast<u16>(v);
        break;
    }

    case UOP_EXC_WR_L: {
        // Odd base: long-misalign byte@ea(31:24)+word@ea+1(23:8)+byte@ea+3(7:0).
        const u32 v = (u.b == 1) ? exc.pc : 0u;
        const u32 ea = exc.base + u.a;
        if constexpr (cpukind >= M68K_M68020) {
            if (ea & 1) {
                misalign_step = 3; misalign_is_long = 1; misalign_skip = 4;
                misalign_ea = ea; misalign_acc = v; misalign_prog = 0;
                state.bus_cycle.addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.FC = MAKE_FC(0); pins.RW = 1; pins.Addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.UDS = 0; pins.LDS = 1; pins.D = static_cast<u16>((v >> 24) & 0xFF);
                break;
            }
        }
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 1; pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1; pins.D = static_cast<u16>((v >> 16) & 0xFFFF);
        break;
    }

    case UOP_EXC_WR_L2: {
        const u32 v = (u.b == 1) ? exc.pc : 0u;
        const u32 ea = exc.base + u.a + 2;
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 1; pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1; pins.D = static_cast<u16>(v & 0xFFFF);
        break;
    }

    case UOP_EXC_VEC_RD:
        // regs.VBR is always 0 on 68000/68008: no instruction can set it.
        state.op[0].addr = regs.VBR + (exc.vector << 2);
        state.bus_cycle.addr = state.op[0].addr & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0);
        pins.RW = 0; pins.LDS = pins.UDS = 1;
        pins.Addr = state.op[0].addr & cpu_traits<cpukind>::address_mask;
        break;

    case UOP_EXC_SETPC_PF0:
        regs.PC = state.op[0].val;
        // Real hardware/Musashi only chains a second address error here when the first exception
        // in flight was itself a group0 one; a group12 exception's own vector landing on an odd
        // target is not treated the same way.
        if (in_group0 && (regs.PC & 1)) { exc_policy::enter_address_error(*this, regs.PC, 0, true, 1); break; }
        prefetch_stage_program_fetch();
        break;

    case UOP_IAQ0:
        state.bus_cycle_iaq.autovectored = 0;
        pins.DTACK = 0; pins.UDS = pins.LDS = 0;
        pins.FC = 7; pins.RW = 0;
        pins.AS = 0; pins.VMA = pins.VPA = 0;
        break;

    case UOP_IAQ1:
        pins.AS = 1;
        state.bus_cycle_iaq.ilevel = state.exception.interrupt.new_I;
        pins.Addr = state.bus_cycle_iaq.ilevel << 1;
        break;

    case UOP_IAQ2: {
        bool done = pins.DTACK;
        if (!done && pins.VPA) {
#ifdef M68K_E_CLOCK
            if ((state.e_clock_count == 3) && (!pins.VMA)) pins.VMA = 1;
            if ((state.e_clock_count == 9) && pins.VMA) {
                state.bus_cycle_iaq.vector_number = 0x18 + state.bus_cycle_iaq.ilevel;
                state.bus_cycle_iaq.autovectored = 1;
                done = true;
            }
#else
            state.bus_cycle_iaq.vector_number = 0x18 + state.bus_cycle_iaq.ilevel;
            state.bus_cycle_iaq.autovectored = 1;
            done = true;
#endif
        }
        if (!done) uop_pc--;
        break;
    }

    case UOP_IAQ3:
        pins.FC = 0; pins.AS = 0; pins.DTACK = 0; pins.VPA = 0; pins.VMA = 0;
        break;

    case UOP_IACK:
        state.internal_interrupt_level = state.bus_cycle_iaq.ilevel;
        exc.vector = state.bus_cycle_iaq.vector_number;
        for (auto h : iack_handlers) h.handler[do_debug](h.ptr);
        break;

    case UOP_RST_RD: {
        if (u.a == 0) pins.RESET = 0;
        u32 a;
        if (u.a < 4) a = u.a << 1;
        else { a = regs.PC; regs.PC += 2; }
        state.bus_cycle.addr = a & cpu_traits<cpukind>::address_mask;
        pins.FC = 6;
        pins.RW = 0; pins.LDS = pins.UDS = 1;
        pins.Addr = a & cpu_traits<cpukind>::address_mask;
        break;
    }

    case UOP_RST_RD3: {
        pins.DTACK = pins.VPA = pins.VMA = 0;
        pins.AS = 0; pins.LDS = pins.UDS = 0;
        const u32 d = pins.D & 0xFFFF;
        switch (u.a) {
            case 0: state.op[0].val = d << 16; break;
            case 1: set_SSP(state.op[0].val | d); break;
            case 2: state.op[0].val = d << 16; break;
            case 3: regs.PC = state.op[0].val | d; regs.SR.I = 7; break;
            case 4: regs.IRC = d; regs.IR = d; break;
            default: regs.IRC = d; regs.IRD = regs.IR;
                     end_instruction<do_debug>(); break;
        }
        break;
    }

    case UOP_STOPPED:
        sample_interrupts();
        if (state.exception.interrupt.on_next_instruction) {
            if constexpr (do_debug) DBG_EVENT(dbg.events.IRQ);
            halted = 0;
            regs.PC += 4;
            exc_policy::enter_interrupt(*this);
            waits = 5;
            break;
        }
        uop_pc--;
        break;

    case UOP_ILLEGAL:
        exc_policy::enter_illegal_instruction(*this);
        break;
