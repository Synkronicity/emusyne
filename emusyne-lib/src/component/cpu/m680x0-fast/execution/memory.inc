    case UOP_RD_EA: {
        const u32 sz = u.a;
        const u32 reg = ins->ea[u.b].reg;
        const auto kind = ins->ea[u.b].kind;
        const u32 adj = (sz == 1 && reg == 7) ? 2 : sz;
        const u32 ea = (kind == M68x::AM_address_register_indirect_with_predecrement)
                         ? regs.A[reg] - adj : regs.A[reg];
        if ((ea & 1) && sz != 1 && cpu_policy::strict_data_alignment) {
            if (kind == M68x::AM_address_register_indirect_with_predecrement) regs.A[reg] = ea;
            else if (kind == M68x::AM_address_register_indirect_with_postincrement)
                regs.A[reg] += ((u.c & 2) && u.b == 1) ? 0
                             : (sz == 4)                        ? ((u.c & 2) ? 2 : 0)
                             : adj;
            exc_policy::enter_address_error(*this, ea, 0, false, (u.c & 1) ? 1 : 0,
                ((((u.c & 2) || ((u.c & 1) && sz != 4)) ? 2 : 0) + 2 * fault_imm_words()));
            break;
        }
        if (kind == M68x::AM_address_register_indirect_with_predecrement) regs.A[reg] = ea;
        else if (kind == M68x::AM_address_register_indirect_with_postincrement) regs.A[reg] += adj;
        state.op[0].addr = ea;
        // 010/020/040 Scc <mem> is write-only, no read; only 68000 keeps the read.
        if constexpr (cpukind >= M68K_M68010) {
            if (ins->family == M68x::FAM_SCC) { scc_suppress_read = 1; break; }
        }
        // 68020/040 misaligned data word/long read: split at the bus into byte+[word]+byte
        // pieces: word@odd = LDS byte@ea + UDS byte@ea+1; long@odd = LDS byte@ea + word@ea+1
        // + UDS byte@ea+3. Program-space, pc-relative, misaligned reads use a different
        // decomposition, N full aligned words.
        if constexpr (cpukind >= M68K_M68020) {
            if ((sz == 2 || sz == 4) && (ea & 1)) {
                misalign_step = (sz == 4) ? 3 : 2; misalign_ea = ea; misalign_acc = 0; misalign_prog = 0;
                state.bus_cycle.addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.FC = MAKE_FC(0); pins.RW = 0; pins.Addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.UDS = 0; pins.LDS = 1;
                break;
            }
        }
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0);
        pins.RW = 0;
        pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        if (sz == 1) { pins.UDS = (ea & 1) ? 0 : 1; pins.LDS = (ea & 1) ? 1 : 0; }
        else { pins.UDS = pins.LDS = 1; }
        break;
    }

    case UOP_RD_EA_RL: {
        const u32 reg = ins->ea[u.b].reg;
        const u32 ea = regs.A[reg] - 4;
        state.op[0].addr = ea;
        const u32 lo = ea + 2;
        if (lo & 1) { exc_policy::enter_address_error(*this, lo, 0, false, 0, 2); break; }
        regs.A[reg] = ea;
        state.bus_cycle.addr = lo & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 0; pins.Addr = lo & cpu_traits<cpukind>::address_mask; pins.UDS = pins.LDS = 1;
        break;
    }

    case UOP_RD3_RLO:
        state.op[0].val = pins.D & 0xFFFF;
        pins.DTACK = pins.VPA = pins.VMA = 0; pins.AS = 0; pins.LDS = pins.UDS = 0;
        break;

    case UOP_RD_RHI:
        state.bus_cycle.addr = state.op[0].addr & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 0; pins.Addr = state.op[0].addr & cpu_traits<cpukind>::address_mask; pins.UDS = pins.LDS = 1;
        break;

    case UOP_RD3_RHI:
        state.op[0].val |= (pins.D & 0xFFFF) << 16;
        pins.DTACK = pins.VPA = pins.VMA = 0; pins.AS = 0; pins.LDS = pins.UDS = 0;
        break;

    case UOP_RD1:
        if (scc_suppress_read) { scc_suppress_read = 0; pins.DTACK = 1; break; } // write-only Scc: no read cycle
        pins.AS = 1;
        break;

    case UOP_RD2:
        sample_interrupts();
        if (!pins.DTACK) uop_pc--;
        break;

    case UOP_RD3:
        if (misalign_step == 2) {
            // 020/040 misaligned word, piece 1 -> value's high byte: byte@ea = the low lane of
            // the aligned cell. Piece 2 reads byte@ea+1: data = native UDS byte; program = full
            // word@(ea+1).
            misalign_acc = (pins.D & 0xFF) << 8;
            misalign_step = 1;
            state.bus_cycle.addr = (misalign_ea + 1) & cpu_traits<cpukind>::address_mask;
            pins.FC = (misalign_fc != 0xFF) ? misalign_fc : MAKE_FC(misalign_prog ? 1 : 0); pins.RW = 0;
            pins.Addr = (misalign_ea + 1) & cpu_traits<cpukind>::address_mask;
            pins.UDS = 1; pins.LDS = misalign_prog ? 1 : 0; pins.DTACK = 0;
            uop_pc -= 3;
            break;
        }
        if (misalign_step == 1) {
            // piece 2 (UDS byte@ea+1, high lane) -> value's low byte.
            misalign_acc |= (pins.D >> 8) & 0xFF;
            state.op[0].val = misalign_acc;
            misalign_step = 0;
            pins.DTACK = pins.VPA = pins.VMA = 0; pins.AS = 0; pins.LDS = pins.UDS = 0;
            break;
        }
        state.op[0].val = (u.a == 1) ? ((state.op[0].addr & 1) ? (pins.D & 0xFF) : ((pins.D >> 8) & 0xFF))
                                     : pins.D;
        pins.DTACK = pins.VPA = pins.VMA = 0;
        pins.AS = 0;
        pins.LDS = pins.UDS = 0;
        break;

    case UOP_RD3_HI:
        if (misalign_step == 3) { // long misalign piece 1: LDS byte@ea -> bits 24-31
            misalign_acc = (pins.D & 0xFF) << 24; misalign_step = 2;
            state.bus_cycle.addr = (misalign_ea + 1) & cpu_traits<cpukind>::address_mask;
            pins.FC = (misalign_fc != 0xFF) ? misalign_fc : MAKE_FC(misalign_prog ? 1 : 0); pins.RW = 0;
            pins.Addr = (misalign_ea + 1) & cpu_traits<cpukind>::address_mask;
            pins.UDS = pins.LDS = 1; pins.DTACK = 0;
            uop_pc -= 3; break;
        }
        if (misalign_step == 2) { // long misalign piece 2: word@ea+1 -> bits 8-23
            misalign_acc |= (pins.D & 0xFFFF) << 8; misalign_step = 1;
            state.bus_cycle.addr = (misalign_ea + 3) & cpu_traits<cpukind>::address_mask;
            pins.FC = (misalign_fc != 0xFF) ? misalign_fc : MAKE_FC(misalign_prog ? 1 : 0); pins.RW = 0;
            pins.Addr = (misalign_ea + 3) & cpu_traits<cpukind>::address_mask;
            // piece 3 (byte@ea+3): data = native UDS byte; program = full word@(ea+3).
            pins.UDS = 1; pins.LDS = misalign_prog ? 1 : 0; pins.DTACK = 0;
            uop_pc -= 3; break;
        }
        if (misalign_step == 1) { // long misalign piece 3: UDS byte@ea+3 -> bits 0-7
            misalign_acc |= (pins.D >> 8) & 0xFF;
            state.op[0].val = misalign_acc; misalign_step = 0;
            pins.DTACK = pins.VPA = pins.VMA = 0; pins.AS = 0; pins.LDS = pins.UDS = 0;
            uop_pc += 4; break;
        }
        state.op[0].val = pins.D << 16;
        pins.DTACK = pins.VPA = pins.VMA = 0;
        pins.AS = 0;
        pins.LDS = pins.UDS = 0;
        break;

    case UOP_RD_LO:
        state.bus_cycle.addr = (state.op[0].addr + 2) & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(u.a ? 1 : 0);
        pins.RW = 0;
        pins.Addr = (state.op[0].addr + 2) & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1;
        break;

    case UOP_RD3_LO:
        state.op[0].val |= pins.D;
        pins.DTACK = pins.VPA = pins.VMA = 0;
        pins.AS = 0;
        pins.LDS = pins.UDS = 0;
        break;

    case UOP_MOVE_M_SETUP: {
        const u32 sz = u.a;
        const u32 reg = ins->ea[1].reg;
        const auto kind = ins->ea[1].kind;
        const u32 adj = (sz == 1 && reg == 7) ? 2 : sz;
        const u16 old_ccr = regs.SR.u;
        const u32 src = (u.b == ASRC_MEM) ? state.op[0].val : get_r(&ins->ea[0], sz);
        const u32 mask = sz == 1 ? 0xFFu : sz == 2 ? 0xFFFFu : 0xFFFFFFFFu;
        const u32 msb = sz == 1 ? 0x80u : sz == 2 ? 0x8000u : 0x80000000u;
        regs.SR.C = regs.SR.V = 0;
        regs.SR.Z = (src & mask) == 0;
        regs.SR.N = !!(src & msb);
        state.instruction.result = src;
        const u32 ea = (kind == M68x::AM_address_register_indirect_with_predecrement)
                           ? regs.A[reg] - adj : regs.A[reg];
        if ((ea & 1) && sz != 1 && cpu_policy::strict_data_alignment) {
            // A faulting write never actually happens, so real hardware leaves SR completely
            // untouched -- corpus-verified (chunk_09984.bin index 777, MOVE.w D0,(d16,A1)
            // landing on an odd address, 68010/Musashi oracle: reference SR keeps its ORIGINAL
            // C bit, jocasta's previous sz==4-only restore left it clobbered for word-size
            // faults). Widening the "reg_like" restore to any faulting size is 68010+-ONLY --
            // 68000's OWN sz==4-only gate is independently MAME-sourced/authoritative (verified:
            // applying this unconditionally regressed the 68000 baseline from 127/127 to 51/127).
            const bool reg_like = (u.b != ASRC_MEM) || (ins->ea[0].kind == AM_immediate);
            if constexpr (cpukind == M68K_M68000) {
                if (sz == 4) {
                    if (reg_like) regs.SR.u = old_ccr;
                    else regs.SR.N = !!(src & 0x8000);
                }
            } else {
                if (reg_like) regs.SR.u = old_ccr;
                else if (sz == 4) regs.SR.N = !!(src & 0x8000);
            }
            const auto sk = ins->ea[0].kind;
            const u32 sw = (sk == AM_immediate)                                                                                                                                                 ? ((sz == 4) ? 2u : 1u)
                         : (sk == AM_absolute_long_data)                                                                                                                                                 ? 2
                         : ((sk >= AM_address_register_indirect_with_displacement && sk <= AM_absolute_short_data)
                            || sk == AM_program_counter_with_displacement || sk == AM_program_counter_with_index) ? 1 : 0;
            exc_policy::enter_address_error(*this, ea, 1, false, 0, 2 + 2 * sw);
            break;
        }
        if (kind == M68x::AM_address_register_indirect_with_predecrement) regs.A[reg] = ea;
        else if (kind == M68x::AM_address_register_indirect_with_postincrement) regs.A[reg] += adj;
        state.op[1].addr = ea;
        // 68020/040 misaligned WORD/LONG write: byte+[word]+byte.
        if constexpr (cpukind >= M68K_M68020) {
            if ((sz == 2 || sz == 4) && (ea & 1)) {
                misalign_step = (sz == 4) ? 3 : 2; misalign_is_long = (sz == 4); misalign_skip = 4;
                misalign_ea = ea; misalign_acc = src; misalign_prog = 0;
                state.bus_cycle.addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.FC = MAKE_FC(0); pins.RW = 1; pins.Addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.UDS = 0; pins.LDS = 1;
                pins.D = static_cast<u16>((sz == 4) ? ((src >> 24) & 0xFF) : ((src >> 8) & 0xFF));
                break;
            }
        }
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0);
        pins.RW = 1;
        pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        if (sz == 1) { pins.UDS = (ea & 1) ? 0 : 1; pins.LDS = (ea & 1) ? 1 : 0; pins.D = static_cast<u16>((src & 0xFF) * 0x0101u); }
        else if (sz == 4) { pins.UDS = pins.LDS = 1; pins.D = static_cast<u16>(src >> 16); }
        else { pins.UDS = pins.LDS = 1; pins.D = static_cast<u16>(src); }
        break;
    }

    case UOP_LINK_SETUP:
        state.op[0].val = regs.IRC & 0xFFFF;
        prefetch_stage_program_fetch();
        break;

    case UOP_LINK_PUSH: {
        const u32 reg = ins->ea[0].reg;
        // LINK A7,#d on 68010+: the value actually written is the already-decremented, new SP,
        // not An's pre-decrement value. Real 68000 does NOT have this quirk.
        const u32 old_val = regs.A[reg];
        regs.A[7] -= 4;
        const u32 sp = regs.A[7];
        const u32 push = (reg == 7 && cpukind >= M68K_M68010) ? sp : old_val;
        state.op[1].addr = sp;
        state.instruction.result = push;
        regs.A[reg] = sp;
        regs.A[7] = sp + static_cast<u32>(static_cast<i32>(static_cast<i16>(state.op[0].val)));
        if ((sp & 1) && cpu_policy::strict_data_alignment) { exc_policy::enter_address_error(*this, sp, 1, false); break; }
        state.bus_cycle.addr = sp & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 1; pins.Addr = sp & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1; pins.D = static_cast<u16>(push >> 16);
        break;
    }

    // 68020+ LINK.L: the full 32-bit displacement, no i16 sign-extension needed.
    case UOP_LINKL_PUSH: {
        const u32 reg = ins->ea[0].reg;
        const u32 old_val = regs.A[reg];
        regs.A[7] -= 4;
        const u32 sp = regs.A[7];
        const u32 push = (reg == 7) ? sp : old_val;
        state.op[1].addr = sp;
        state.instruction.result = push;
        regs.A[reg] = sp;
        regs.A[7] = sp + state.op[0].val;
        state.bus_cycle.addr = sp & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 1; pins.Addr = sp & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1; pins.D = static_cast<u16>(push >> 16);
        break;
    }

    // 68020+ CAS2: ea1 using word2 bits 31-28, ea2 using bits 15-12; Rn's top bit selects An
    // vs Dn. No odd-address fault.
    case UOP_CAS2_STASH_EXT:
        moves_ext = state.op[0].val;
        break;

    case UOP_CAS2_RD_SETUP: {
        const u32 reg = u.a ? ((moves_ext >> 12) & 15) : ((moves_ext >> 28) & 15);
        const u32 ea = (reg & 8) ? regs.A[reg & 7] : regs.D[reg & 7];
        state.op[0].addr = ea;
        if constexpr (cpukind >= M68K_M68020) {
            const u32 sz = ins->sz;
            if ((ea & 1) && (sz == 2 || sz == 4)) {
                misalign_step = (sz == 4) ? 3 : 2; misalign_ea = ea; misalign_acc = 0; misalign_prog = 0;
                state.bus_cycle.addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.FC = MAKE_FC(0); pins.RW = 0; pins.Addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.UDS = 0; pins.LDS = 1;
                break;
            }
        }
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 0; pins.Addr = ea & cpu_traits<cpukind>::address_mask; pins.UDS = pins.LDS = 1;
        break;
    }

    case UOP_CAS2_RD1_DONE:
        cas2_dest1 = state.op[0].val;
        pins.FC = MAKE_FC(0); pins.RW = 0; pins.UDS = pins.LDS = 1;
        break;

    // res1's flags are set first; only if res1==0, compare1 matched, does res2 get computed
    // at all, and its flags overwrite res1's. Both dest1/dest2 were read unconditionally.
    case UOP_CAS2_FINISH: {
        const u32 sz = ins->sz;
        const u32 word2 = moves_ext;
        const u32 dest1 = cas2_dest1;
        const u32 dest2 = state.op[0].val;
        const u32 dc1_reg = (word2 >> 16) & 7;
        const u32 dc2_reg = word2 & 7;
        CMP(get_dr(dc1_reg, sz), dest1, sz);
        bool matched = regs.SR.Z;
        if (matched) {
            CMP(get_dr(dc2_reg, sz), dest2, sz);
            matched = regs.SR.Z;
        }
        if (matched) {
            state.instruction.temp = (word2 >> 22) & 7; // Du1 reg
            state.instruction.result = (word2 >> 6) & 7; // Du2 reg
            uop_pc = SEQ_CAS2_WRITE[sz == 4 ? 1 : 0];
            break;
        }
        if (sz == 2) {
            regs.D[dc1_reg] = (word2 & 0x80000000u) ? static_cast<u32>(static_cast<i32>(static_cast<i16>(dest1)))
                                                     : (regs.D[dc1_reg] & 0xFFFF0000u) | (dest1 & 0xFFFF);
            regs.D[dc2_reg] = (word2 & 0x8000u) ? static_cast<u32>(static_cast<i32>(static_cast<i16>(dest2)))
                                                 : (regs.D[dc2_reg] & 0xFFFF0000u) | (dest2 & 0xFFFF);
        } else {
            regs.D[dc1_reg] = dest1;
            regs.D[dc2_reg] = dest2;
        }
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_CAS2_WR_SETUP: {
        const u32 reg = u.a ? ((moves_ext >> 12) & 15) : ((moves_ext >> 28) & 15);
        const u32 base_ea = (reg & 8) ? regs.A[reg & 7] : regs.D[reg & 7];
        const u32 du_reg = u.a ? state.instruction.result : state.instruction.temp;
        const u32 val = get_dr(du_reg, ins->sz);
        const u32 ea = base_ea + (u.b ? 2 : 0);
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 1; pins.Addr = ea & cpu_traits<cpukind>::address_mask; pins.UDS = pins.LDS = 1;
        pins.D = (ins->sz == 4) ? (u.b ? static_cast<u16>(val & 0xFFFF) : static_cast<u16>(val >> 16))
                                 : static_cast<u16>(val);
        break;
    }

    case UOP_CHK_REFILL_PF0:
        if constexpr (cpukind >= M68K_M68020) {
            const bool full_advanced_pc = ea_ext1_did_full_format &&
                (ea_ext1_bdsize >= 2 || ea_ext1_iis != 0);
            if (!full_advanced_pc) regs.PC -= 2;
        }
        prefetch_stage_program_fetch();
        break;

    case UOP_PEA_SKIP_SHIFT_IF_FULL:
        if (ea_ext1_did_full_format) uop_pc += u.b;
        break;

    case UOP_UNLK_READ: {
        const u32 ea = regs.A[ins->ea[0].reg];
        state.op[0].addr = ea;
        if ((ea & 1) && cpu_policy::strict_data_alignment) { exc_policy::enter_address_error(*this, ea, 0, false, 0, 2); break; }
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 0; pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1;
        break;
    }

    case UOP_UNLK_WRITE:
        regs.A[7] = regs.A[ins->ea[0].reg] + 4;
        regs.A[ins->ea[0].reg] = state.op[0].val;
        prefetch_stage_program_fetch();
        break;

    case UOP_MOVE_PREDEC_SETUP: {
        const u32 sz = u.a;
        const u32 reg = ins->ea[1].reg;
        const u32 adj = (sz == 1 && reg == 7) ? 2 : sz;
        const u32 src = (u.b == ASRC_MEM) ? state.op[0].val : get_r(&ins->ea[0], sz);
        const u32 mask = sz == 1 ? 0xFFu : sz == 2 ? 0xFFFFu : 0xFFFFFFFFu;
        const u32 msb = sz == 1 ? 0x80u : sz == 2 ? 0x8000u : 0x80000000u;
        regs.SR.C = regs.SR.V = 0;
        regs.SR.Z = (src & mask) == 0;
        regs.SR.N = !!(src & msb);
        state.instruction.result = src;
        const u32 ea = regs.A[reg] - adj;
        regs.A[reg] = ea;
        state.op[0].addr = ea;
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_WR_LO:
        state.bus_cycle.addr = (state.op[1].addr + 2) & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0);
        pins.RW = 1;
        pins.Addr = (state.op[1].addr + 2) & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1;
        pins.D = static_cast<u16>(state.instruction.result);
        break;

    case UOP_WR1:
        pins.AS = 1;
        break;

    case UOP_WR2:
        sample_interrupts();
        if (!pins.DTACK) uop_pc--;
        break;

    case UOP_WR3:
        if (misalign_step >= 2) {
            if (misalign_step == 3) { // word@ea+1 (bits 8..23)
                state.bus_cycle.addr = (misalign_ea + 1) & cpu_traits<cpukind>::address_mask;
                pins.Addr = (misalign_ea + 1) & cpu_traits<cpukind>::address_mask;
                pins.UDS = 1; pins.LDS = 1; pins.D = static_cast<u16>((misalign_acc >> 8) & 0xFFFF);
            } else if (misalign_is_long) { // byte@ea+3, UDS, bits 0..7
                state.bus_cycle.addr = (misalign_ea + 3) & cpu_traits<cpukind>::address_mask;
                pins.Addr = (misalign_ea + 3) & cpu_traits<cpukind>::address_mask;
                pins.UDS = 1; pins.LDS = 0; pins.D = static_cast<u16>((misalign_acc & 0xFF) << 8);
            } else { // byte@ea+1, UDS, low byte
                state.bus_cycle.addr = (misalign_ea + 1) & cpu_traits<cpukind>::address_mask;
                pins.Addr = (misalign_ea + 1) & cpu_traits<cpukind>::address_mask;
                pins.UDS = 1; pins.LDS = 0; pins.D = static_cast<u16>((misalign_acc & 0xFF) << 8);
            }
            pins.FC = (misalign_fc != 0xFF) ? misalign_fc : MAKE_FC(misalign_prog ? 1 : 0); pins.RW = 1;
            misalign_step--; pins.DTACK = 0;
            uop_pc -= 3; break;
        }
        if (misalign_step == 1) {
            misalign_step = 0;
            if (misalign_is_long) { misalign_is_long = 0; uop_pc += misalign_skip; }
        }
        pins.DTACK = pins.VPA = pins.VMA = 0;
        pins.AS = 0;
        pins.LDS = pins.UDS = 0;
        break;

    case UOP_WR_RMW: {
        if (rmw_skip_write) { rmw_skip_write = false; uop_pc += 2; break; }
        const u32 sz = u.a;
        const u32 ea = state.op[0].addr;
        if ((ea & 1) && sz != 1 && cpu_policy::strict_data_alignment) {
            const auto sk = ins->ea[0].kind;
            const u32 sw = (sk == AM_immediate)                                                                                                                                                 ? ((ins->sz == 4) ? 2u : 1u)
                         : (sk == AM_absolute_long_data)                                                                                                                                                 ? 2
                         : ((sk >= AM_address_register_indirect_with_displacement && sk <= AM_absolute_short_data)
                            || sk == AM_program_counter_with_displacement || sk == AM_program_counter_with_index) ? 1 : 0;
            exc_policy::enter_address_error(*this, ea, 1, false, 0, 2 + 2 * sw);
            exc.ir = regs.IR & 0xFFFF;
            exc.first_word = (exc.first_word & 0x1F) | (exc.ir & 0xFFE0);
            break;
        }
        // 68020/040 misaligned WORD write: two byte cycles, LDS byte@ea = result hi byte, UDS
        // byte@ea+1 = result lo byte.
        if constexpr (cpukind >= M68K_M68020) {
            if (sz == 2 && (ea & 1)) {
                misalign_step = 2; misalign_ea = ea; misalign_acc = state.instruction.result; misalign_prog = 0;
                state.bus_cycle.addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.FC = MAKE_FC(0); pins.RW = 1; pins.Addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.UDS = 0; pins.LDS = 1; pins.D = static_cast<u16>((state.instruction.result >> 8) & 0xFF);
                break;
            }
        }
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0);
        pins.RW = 1;
        pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        if (sz == 1) { pins.UDS = (ea & 1) ? 0 : 1; pins.LDS = (ea & 1) ? 1 : 0; pins.D = static_cast<u16>((state.instruction.result & 0xFF) * 0x0101u); }
        else { pins.UDS = pins.LDS = 1; pins.D = static_cast<u16>(state.instruction.result); }
        break;
    }

    case UOP_WR_RMW_HI: {
        const u32 ea = state.op[0].addr;
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 1; pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1; pins.D = static_cast<u16>(state.instruction.result >> 16);
        break;
    }

    case UOP_WR_RMW_LO: {
        // 68020/040 misaligned LONG RMW write: byte@ea + word@ea+1 + byte@ea+3.
        if constexpr (cpukind >= M68K_M68020) {
            if (misalign_step == 0 && (state.op[0].addr & 1)) {
                misalign_step = 3; misalign_is_long = 1; misalign_skip = 3;
                misalign_ea = state.op[0].addr; misalign_acc = state.instruction.result; misalign_prog = 0;
                state.bus_cycle.addr = (misalign_ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.FC = MAKE_FC(0); pins.RW = 1; pins.Addr = (misalign_ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.UDS = 0; pins.LDS = 1; pins.D = static_cast<u16>((misalign_acc >> 24) & 0xFF);
                break;
            }
        }
        const u32 ea = state.op[0].addr + 2;
        if ((ea & 1) && cpu_policy::strict_data_alignment) {
            if (ins->ea[1].kind == AM_address_register_indirect_with_predecrement) regs.A[ins->ea[1].reg] += 4;
            const auto sk = ins->ea[0].kind;
            const u32 sw = (sk == AM_immediate)                                                                                                                                                 ? 2u
                         : (sk == AM_absolute_long_data)                                                                                                                                                 ? 2
                         : ((sk >= AM_address_register_indirect_with_displacement && sk <= AM_absolute_short_data)
                            || sk == AM_program_counter_with_displacement || sk == AM_program_counter_with_index) ? 1 : 0;
            exc_policy::enter_address_error(*this, ea, 1, false, 0, 2 + 2 * sw); break;
        }
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 1; pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1; pins.D = static_cast<u16>(state.instruction.result & 0xFFFF);
        break;
    }

    case UOP_EA_EXT1: {
        const u32 ext = regs.IRC & 0xFFFF;
        const auto &ea = ins->ea[u.b];
        u32 addr;
        const bool silent_consume = (u.a & 0x80) != 0;
        ea_ext1_shift_pending = (u.a & 1) != 0;
        const auto ea_plan = ea_policy<cpukind>::decode_extension_word(*this, ext, ea);
        ea_ext1_bdsize = ea_plan.bdsize;
        ea_ext1_iis = ea_plan.iis;
        ea_ext1_need_bd_fetch = ea_plan.need_bd_fetch;
        ea_ext1_need_indirect = ea_plan.need_indirect;
        if (ea_plan.indirect_is_program) ea_ext1_indirect_is_program = true;
        if (ea_plan.did_full_format) ea_ext1_index_val = ea_plan.index_val;
        if constexpr (cpu_traits<cpukind>::table_timing) {
            if (ea_plan.did_full_format) pending_cycle_charge += EA_IDX_CYCLE_TABLE[ext & 0x3F];
        }
        addr = ea_plan.addr;
        state.op[0].addr = addr;
        ea_ext1_did_full_format = ea_plan.did_full_format;
        if (silent_consume && !ea_ext1_need_bd_fetch && !ea_ext1_need_indirect) {
            if (!(u.a & 0x04)) prefetch_advance_consumed_word();
            ea_ext1_shift_pending = false;
            break;
        }
        if ((u.a & 0x02) && !ea_ext1_shift_pending && (u.c != 1) &&
            (addr & 1) && (cpukind == M68K_M68010)) {
            ea_ext1_pf_suppress = true;
        }
        if ((u.a & 0x02) && !ea_ext1_shift_pending && ea_ext1_need_indirect) {
            const u32 bd_i0 = ea_ext1_bdsize >= 2 ? ea_ext1_bdsize - 1 : 0;
            const u32 outer_i0 = (ea_ext1_iis & 3) ? (ea_ext1_iis & 3) - 1 : 0;
            if (bd_i0 == 0 && outer_i0 == 0) {
                ea_ext1_need_indirect = false;
                ea_ext1_indirect_return_pc = uop_pc;
                ea_ext1_indirect_early_redirect = true;
                uop_pc = SEQ_EA_EXT1_IND[0][0];
                break;
            }
        }
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_RD_AT: {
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
            ea_deref_was_indirect = true; // final operand read is DATA even for pc-rel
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
        // A memory-indirect dereference lands the final read in DATA space even for a
        // pc-relative EA.
        const bool prog = (u.b != 0) && !ea_deref_was_indirect;
        ea_deref_was_indirect = false;
        if ((ea & 1) && sz != 1 && cpu_policy::strict_data_alignment) {
            exc_policy::enter_address_error(*this, ea, 0, prog, 0, u.c * 2 + 2 * fault_imm_words(), 0);
            // A pc-relative operand read carries program FC but it is still a mid-instruction
            // data access: the 68010+ frame stacks the stream pc for it, not the fault target the
            // way a true branch-target fetch fault does.
            if (prog) exc.pc = last_decode_pc + 2 + u.c * 2 + 2 * fault_imm_words();
            break;
        }
        // 010/020/040 Scc <mem> write-only
        if constexpr (cpukind >= M68K_M68010) {
            if (ins->family == M68x::FAM_SCC) { scc_suppress_read = 1; break; }
        }
        // 68020/040 misaligned WORD/LONG operand read -- for BOTH data and program (pc-relative)
        // space. MAME reads a misaligned pc-relative operand the same way it reads a misaligned data
        // operand: N aligned full-WORD bus cycles at floor addresses (see UOP_RD_EA's block), then
        // extracts. Program-space was previously excluded (&& !prog), which let pc-relative misaligned
        // reads fall through to a single aligned-DOWN word/long cycle -> WRONG bytes (e.g. SUBA.l
        // (d16,PC) at an odd EA read the aligned long, off by one byte). Carry the program FC through
        // misalign_prog so the piece reads stay in program space.
        if constexpr (cpukind >= M68K_M68020) {
            if ((sz == 2 || sz == 4) && (ea & 1)) {
                misalign_step = (sz == 4) ? 3 : 2; misalign_ea = ea; misalign_acc = 0; misalign_prog = prog ? 1 : 0;
                state.bus_cycle.addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.FC = MAKE_FC(prog ? 1 : 0); pins.RW = 0; pins.Addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                // program (pc-relative) reads the aligned cell as a full word; data reads the low byte.
                pins.UDS = prog ? 1 : 0; pins.LDS = 1;
                break;
            }
        }
        // PC-relative byte operand reads on 020/040 come off the word-sized program-fetch path:
        // a full aligned WORD bus cycle in program space, not a native byte cycle, even when the
        // EA reached data space via a memory-indirect dereference: only the FC drops to data.
        const bool pcrel_byte_word = (u.b != 0) && (sz == 1) && (cpukind >= M68K_M68020);
        const u32 raddr = pcrel_byte_word ? (ea & ~1u) : ea;
        state.bus_cycle.addr = raddr & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(prog ? 1 : 0);
        pins.RW = 0;
        pins.Addr = raddr & cpu_traits<cpukind>::address_mask;
        if (sz == 1 && !pcrel_byte_word) { pins.UDS = (ea & 1) ? 0 : 1; pins.LDS = (ea & 1) ? 1 : 0; }
        else { pins.UDS = pins.LDS = 1; }
        break;
    }

    case UOP_EA_ABSL:
        state.op[0].addr = (regs.IRC & 0xFFFF) << 16;
        prefetch_stage_program_fetch();
        break;

    case UOP_EA_ABSL_LO:
        state.op[0].addr |= (state.bus_cycle.data & 0xFFFF);
        prefetch_reload_ir_latched_word();
        if (u.a && (u.b != 1) && (state.op[0].addr & 1) && (cpukind == M68K_M68010)) {
            ea_ext1_pf_suppress = true;
        }
        prefetch_stage_program_fetch();
        break;

    case UOP_FETCH_IMM:
        state.op[0].val = regs.IRC & 0xFFFF;
        if (u.a == 1) { prefetch_advance_consumed_word(); break; }
        prefetch_stage_program_fetch();
        break;

    case UOP_FETCH_IMM_HI:
        state.op[0].val = (regs.IRC & 0xFFFF) << 16;
        if (u.a == 1) { prefetch_advance_consumed_word(); break; }
        prefetch_stage_program_fetch();
        break;

    case UOP_FETCH_IMM_LO:
        state.op[0].val |= (regs.IRC & 0xFFFF);
        if (u.a == 1) { prefetch_advance_consumed_word(); break; }
        prefetch_stage_program_fetch();
        break;

    case UOP_ALUI: {
        const u32 imm = state.op[0].val;
        const u32 b = get_dr(ins->ea[0].reg, ins->sz);
        u32 r = 0;
        switch (u.a) {
            case AOP_ADD: r = ADD(imm, b, ins->sz, 0); break;
            case AOP_SUB: r = SUB(imm, b, ins->sz, 0, 1); break;
            case AOP_AND: r = AND(imm, b, ins->sz); break;
            case AOP_OR: r = OR(imm, b, ins->sz); break;
            case AOP_EOR: r = EOR(imm, b, ins->sz); break;
            case AOP_CMP: CMP(imm, b, ins->sz); break;
            default: break;
        }
        if (u.a != AOP_CMP) set_dr(ins->ea[0].reg, r, ins->sz);
        prefetch_stage_program_fetch();
        break;
    }

    // CLR's 68010+ write-only path (see m680x0_uop.h's doc on UOP_CLR_EA_SETUP): mirrors
    // UOP_RD_EA's address-register-indirect-family EA computation (indirect/postincrement/
    // predecrement, register adjustment included) but performs NO read and NO fault check of
    // its own -- the real 68010+ silicon issues a single WRITE only, so the fault (if the
    // computed address is odd) is left entirely to the following UOP_UNARY_M(UNA_CLR) +
    // push_rmw_tail()'s existing UOP_WR_RMW*/checks, unmodified and already correct for the
    // single-operand RMW family (NEG/NOT/NEGX share these exact uops).
    case UOP_CLR_EA_SETUP: {
        const u32 sz = u.a;
        const u32 reg = ins->ea[0].reg;
        const auto kind = ins->ea[0].kind;
        const u32 adj = (sz == 1 && reg == 7) ? 2 : sz;
        const u32 ea = (kind == M68x::AM_address_register_indirect_with_predecrement)
                           ? regs.A[reg] - adj : regs.A[reg];
        if (kind == M68x::AM_address_register_indirect_with_predecrement) regs.A[reg] = ea;
        else if (kind == M68x::AM_address_register_indirect_with_postincrement) regs.A[reg] += adj;
        state.op[0].addr = ea;
        prefetch_stage_program_fetch();
        break;
    }

    // A CLR whose single write faults: zero bus activity and no CCR change at all.
    case UOP_CLR_FAULT_CHECK: {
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
            exc_policy::enter_address_error(*this, ea, 1, false, 0, u.b * 2);
        }
        break;
    }

    case UOP_MOVEM_RESOLVE_EA: {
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
        break;
    }

    case UOP_JMP_EA_TO_TARGET:
        state.op[0].val = state.op[0].addr;
        break;

    case UOP_JSR_SNAPSHOT_RESULT:
        state.instruction.result = regs.PC;
        break;

    case UOP_JMP_RESOLVE_EA: {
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
        break;
    }

    case UOP_UNARY_M: {
        const u32 sz = ins->sz;
        const u32 v = state.op[0].val;
        const u32 mask = sz == 1 ? 0xFFu : sz == 2 ? 0xFFFFu : 0xFFFFFFFFu;
        const u32 msb = sz == 1 ? 0x80u : sz == 2 ? 0x8000u : 0x80000000u;
        switch (u.a) {
            case UNA_CLR: state.instruction.result = 0; regs.SR.C = regs.SR.V = regs.SR.N = 0; regs.SR.Z = 1; break;
            case UNA_NEG: state.instruction.result = SUB(v, 0, sz, 0, 1); break;
            case UNA_NEGX: state.instruction.result = SUB(v, 0, sz, 1, 1); break;
            case UNA_NOT: { const u32 r = (~v) & mask; state.instruction.result = r;
                             regs.SR.C = regs.SR.V = 0; regs.SR.Z = r == 0; regs.SR.N = !!(r & msb); break; }
            default: { const u32 r = v & mask;
                             regs.SR.C = regs.SR.V = 0; regs.SR.Z = r == 0; regs.SR.N = !!(r & msb); break; }
        }
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_WR_MOVE_AT: {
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
        const u16 old_ccr = regs.SR.u;
        const u32 src = (u.b == ASRC_MEM) ? state.op[0].val : get_r(&ins->ea[0], sz);
        const u32 mask = sz == 1 ? 0xFFu : sz == 2 ? 0xFFFFu : 0xFFFFFFFFu;
        const u32 msb = sz == 1 ? 0x80u : sz == 2 ? 0x8000u : 0x80000000u;
        regs.SR.C = regs.SR.V = 0;
        regs.SR.Z = (src & mask) == 0;
        regs.SR.N = !!(src & msb);
        state.instruction.result = src;
        const u32 ea = state.op[0].addr;
        if ((ea & 1) && sz != 1 && cpu_policy::strict_data_alignment) {
            // A faulting write never happens, so SR must come out completely untouched, but
            // only for 68010+, regardless of what fed it.
            const bool reg_like = (u.b != ASRC_MEM) || (ins->ea[0].kind == AM_immediate);
            const auto dk0 = ins->ea[1].kind;
            if constexpr (cpukind == M68K_M68000) {
                if (sz == 4) {
                    if (reg_like) {
                        if (dk0 == AM_address_register_indirect_with_displacement || dk0 == AM_address_register_indirect_with_index)
                            regs.SR.u = (regs.SR.u & ~0x3u) | (old_ccr & 0x3u);
                    } else if (dk0 == AM_absolute_long_data)
                        regs.SR.N = !!(src & 0x8000);
                }
            } else {
                regs.SR.u = old_ccr;
            }
            const auto dk = ins->ea[1].kind;
            const auto sk = ins->ea[0].kind;
            // dw = number of extra 16-bit words the DEST's own EA consumes. abs.long ALWAYS
            // consumes exactly 2 (hi+lo) real bus-fetched words regardless of what fed the
            // source -- BUT this is a 68010+-ONLY correction: 68000's OWN "1 word when
            // u.b==ASRC_MEM" formula is independently MAME-sourced/authoritative (verified:
            // unconditionally dropping it regressed the 68000 baseline from 127/127 to 51/127,
            // NEG.w-adjacent GROUP0 FRAME PC mismatch -- reverted before landing, same shape as
            // every other 68000-vs-68010+ divergence this whole session). For 68010+ (Musashi
            // oracle), the old "1 word when ASRC_MEM" special-case was an unverified guess that
            // undercounted by one word for ea_ea's mem-to-abs.long AND imm-to-abs.long MOVE
            // (corpus-verified: chunk_06656.bin index 273, MOVE.l (A0),(abs.L) and index 581,
            // MOVE.l #imm,(abs.L) -- both showed the fault-frame PC's low word exactly 2 (one
            // word) short of the reference until this was gated instead of dropped).
            const u32 dw = (dk == AM_absolute_long_data)
                         ? ((cpukind >= M68K_M68010) ? 2u : ((u.b == ASRC_MEM) ? 1u : 2u))
                         : (dk >= AM_address_register_indirect_with_displacement && dk <= AM_absolute_short_data) ? 1 : 0;
            const u32 sw = (sk == AM_immediate)                                                                                                                                                 ? ((sz == 4) ? 2u : 1u)
                         : (sk == AM_absolute_long_data)                                                                                                                                                 ? 2
                         : ((sk >= AM_address_register_indirect_with_displacement && sk <= AM_absolute_short_data)
                            || sk == AM_program_counter_with_displacement || sk == AM_program_counter_with_index) ? 1 : 0;
            exc_policy::enter_address_error(*this, ea, 1, false, 0, 2 * (dw + sw));
            break;
        }
        // 68020/040 misaligned WORD/LONG write: byte+[word]+byte.
        if constexpr (cpukind >= M68K_M68020) {
            if ((sz == 2 || sz == 4) && (ea & 1)) {
                misalign_step = (sz == 4) ? 3 : 2; misalign_is_long = (sz == 4); misalign_skip = 4;
                misalign_ea = ea; misalign_acc = src; misalign_prog = 0;
                state.bus_cycle.addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.FC = MAKE_FC(0); pins.RW = 1; pins.Addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.UDS = 0; pins.LDS = 1;
                pins.D = static_cast<u16>((sz == 4) ? ((src >> 24) & 0xFF) : ((src >> 8) & 0xFF));
                break;
            }
        }
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0);
        pins.RW = 1;
        pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        if (sz == 1) { pins.UDS = (ea & 1) ? 0 : 1; pins.LDS = (ea & 1) ? 1 : 0; pins.D = static_cast<u16>((src & 0xFF) * 0x0101u); }
        else if (sz == 4) { pins.UDS = pins.LDS = 1; pins.D = static_cast<u16>(src >> 16); }
        else { pins.UDS = pins.LDS = 1; pins.D = static_cast<u16>(src); }
        break;
    }
