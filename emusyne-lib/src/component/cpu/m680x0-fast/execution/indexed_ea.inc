    case UOP_EA_EXT1_BD_FETCH:
        ea_ext1_bd_scratch = regs.IRC & 0xFFFF;
        prefetch_stage_program_fetch();
        break;

    case UOP_EA_EXT1_BD_APPLY_WORD:
        state.op[0].addr += static_cast<u32>(static_cast<i32>(static_cast<i16>(ea_ext1_bd_scratch & 0xFFFF)));
        uop_pc = ea_ext1_bd_return_pc;
        break;

    case UOP_EA_EXT1_BD_FETCH_HI:
        ea_ext1_bd_scratch = (regs.IRC & 0xFFFF) << 16;
        prefetch_stage_program_fetch();
        break;

    case UOP_EA_EXT1_BD_FETCH_LO:
        ea_ext1_bd_scratch |= (regs.IRC & 0xFFFF);
        prefetch_stage_program_fetch();
        break;

    case UOP_EA_EXT1_BD_APPLY_LONG:
        state.op[0].addr += ea_ext1_bd_scratch;
        uop_pc = ea_ext1_bd_return_pc;
        break;

    // 68020+ Bcc.L/BRA.L/BSR.L 32-bit displacement
    case UOP_BRANCH_LONG_FETCH_HI:
        branch_long_disp = (regs.IRC & 0xFFFF) << 16;
        prefetch_stage_program_fetch();
        break;

    case UOP_BRANCH_LONG_FETCH_LO:
        branch_long_disp |= (regs.IRC & 0xFFFF);
        branch_long_ready = true;
        uop_pc = branch_return_pc;
        break;

    // 68020+ full-format EA memory-indirect mini-sequence -- see m680x0_uop.h's
    // UOP_EA_EXT1_IND_BD_FETCH declaration and the redirect checks (UOP_RD_AT etc). Reached
    // ONLY via redirect (never inserted inline), jumps back to ea_ext1_indirect_return_pc at
    // the very end (UOP_EA_EXT1_IND_APPLY). Uses core::ea_ext1_indirect_scratch/_ptr (NOT
    // state.op[1]) so it never collides with a consumer that has its own live use of op[1]
    // (e.g. MOVEM's register mask/position -- MOVEM is NOT wired to this redirect for
    // exactly that reason, see build.cpp note). Real base-displacement (BD), if present, is
    // fetched+applied to op[0].addr FIRST (own fetch/apply steps, textually parallel to
    // UOP_EA_EXT1_BD_* but NOT shared with it, since that pair jumps back to
    // ea_ext1_bd_return_pc directly instead of falling through to the outer-disp/indirect-
    // read steps still needed here). Corpus-verified order (--debug-one 68020, see handoff
    // doc): BD fetch -> outer-displacement fetch -> indirect longword read (2 real DATA-
    // space 16-bit bus reads at the intermediate address) -> apply.
    case UOP_EA_EXT1_IND_BD_FETCH:
        ea_ext1_indirect_scratch = regs.IRC & 0xFFFF;
        prefetch_stage_program_fetch();
        break;

    case UOP_EA_EXT1_IND_BD_APPLY_WORD:
        state.op[0].addr += static_cast<u32>(static_cast<i32>(static_cast<i16>(ea_ext1_indirect_scratch & 0xFFFF)));
        prefetch_stage_program_fetch();
        break;

    case UOP_EA_EXT1_IND_BD_FETCH_HI:
        ea_ext1_indirect_scratch = (regs.IRC & 0xFFFF) << 16;
        prefetch_stage_program_fetch();
        break;

    case UOP_EA_EXT1_IND_BD_FETCH_LO:
        ea_ext1_indirect_scratch |= (regs.IRC & 0xFFFF);
        prefetch_stage_program_fetch();
        break;

    case UOP_EA_EXT1_IND_BD_APPLY_LONG:
        state.op[0].addr += ea_ext1_indirect_scratch;
        prefetch_stage_program_fetch();
        break;

    case UOP_EA_EXT1_IND_OUTER_FETCH:
        ea_ext1_indirect_scratch = regs.IRC & 0xFFFF;
        prefetch_stage_program_fetch();
        break;

    case UOP_EA_EXT1_IND_OUTER_APPLY_WORD:
        ea_ext1_indirect_scratch = static_cast<u32>(static_cast<i32>(static_cast<i16>(ea_ext1_indirect_scratch & 0xFFFF)));
        prefetch_stage_program_fetch();
        break;

    case UOP_EA_EXT1_IND_OUTER_FETCH_HI:
        ea_ext1_indirect_scratch = (regs.IRC & 0xFFFF) << 16;
        prefetch_stage_program_fetch();
        break;

    case UOP_EA_EXT1_IND_OUTER_FETCH_LO:
        ea_ext1_indirect_scratch |= (regs.IRC & 0xFFFF);
        prefetch_stage_program_fetch();
        break;

    case UOP_EA_EXT1_IND_OUTER_APPLY_LONG:
        prefetch_stage_program_fetch();
        break;

    // Longword read at the intermediate address (state.op[0].addr at this point = base + BD,
    // i.e. the pointer's OWN address) -- NOT an instruction-stream PF* fetch, so its FC is NOT
    // the unconditional program-space used by the BD/outer-disp "imm" fetches above. Musashi
    // ground truth (m68ki_get_ea_ix's m68ki_read_32(An+bd[+Xn])): DATA space for an An-relative
    // base, but PROGRAM space for a PC-relative base (m68ki_get_ea_pcix's
    // m68ki_use_program_space() auto-disable is still pending here -- every fetch between it
    // and this read is an "imm" read that doesn't consume it). See
    // core::ea_ext1_indirect_is_program's doc. Odd-address handling deliberately omitted here
    // (matches the accepted, documented Checkpoint 7 gap: 68010+ SST corpus has
    // M68K_EMULATE_ADDRESS_ERROR=OFF, so real hardware's address-error fault on an odd
    // pointer is a known, permanent mismatch already accepted elsewhere in this file --
    // not something to special-case differently just for this new path).
    case UOP_EA_EXT1_IND_RD_HI: {
        if (u.a) ea_ext1_indirect_scratch = 0;
        // Odd intermediate-pointer address: the longword pointer read is misaligned. 68020+ real
        // hardware splits it into byte@ea/word@ea+1/byte@ea+3 rather than faulting.
        if constexpr (cpukind >= M68K_M68020) {
            if (state.op[0].addr & 1) { uop_pc = SEQ_EA_EXT1_IND_MRD; break; }
        }
        const u32 ea = state.op[0].addr & cpu_traits<cpukind>::address_mask;
        state.bus_cycle.addr = ea;
        pins.FC = MAKE_FC(ea_ext1_indirect_is_program ? 1 : 0); pins.RW = 0; pins.Addr = ea; pins.UDS = pins.LDS = 1;
        break;
    }

    case UOP_EA_EXT1_IND_RD1:
        pins.AS = 1;
        break;

    case UOP_EA_EXT1_IND_RD2:
        sample_interrupts();
        if (!pins.DTACK) uop_pc--;
        break;

    case UOP_EA_EXT1_IND_RD_LO: {
        ea_ext1_indirect_ptr = static_cast<u32>(pins.D) << 16;
        pins.DTACK = pins.VPA = pins.VMA = 0;
        pins.AS = 0;
        pins.LDS = pins.UDS = 0;
        const u32 ea = (state.op[0].addr + 2) & cpu_traits<cpukind>::address_mask;
        state.bus_cycle.addr = ea;
        pins.FC = MAKE_FC(ea_ext1_indirect_is_program ? 1 : 0); pins.RW = 0; pins.Addr = ea; pins.UDS = pins.LDS = 1;
        break;
    }

    case UOP_EA_EXT1_IND_RD1B:
        pins.AS = 1;
        break;

    case UOP_EA_EXT1_IND_RD2B:
        sample_interrupts();
        if (!pins.DTACK) uop_pc--;
        break;

    case UOP_EA_EXT1_IND_APPLY: {
        if (ea_ext1_indirect_is_program && (state.bus_cycle.addr == (regs.PC & cpu_traits<cpukind>::address_mask))) {
            ea_ext1_indirect_pf_suppress = true;
            ea_ext1_indirect_pf_fake_value = static_cast<u16>(pins.D);
        }
        ea_ext1_indirect_ptr |= pins.D;
        pins.DTACK = pins.VPA = pins.VMA = 0;
        pins.AS = 0;
        pins.LDS = pins.UDS = 0;
        // Postindexed (iis bit2 set): index is added after the indirect read; preindexed folded
        // the index into the intermediate address.
        const bool deferred = (ea_ext1_iis & 4) != 0;
        state.op[0].addr = ea_ext1_indirect_ptr + (deferred ? ea_ext1_index_val : 0) + ea_ext1_indirect_scratch;
        if (ea_ext1_indirect_early_redirect) {
            ea_ext1_indirect_early_redirect = false;
            prefetch_stage_program_fetch();
        }
        uop_pc = ea_ext1_indirect_return_pc;
        break;
    }

    // Misaligned pointer-read, odd intermediate address, 68020+: byte@ea / word@ea+1 / byte@ea+3.
    case UOP_EA_EXT1_IND_MRD_SETUP0: {
        ea_ext1_indirect_ptr = 0;
        const u32 bus = (state.op[0].addr & ~1u) & cpu_traits<cpukind>::address_mask;
        state.bus_cycle.addr = bus;
        pins.FC = MAKE_FC(ea_ext1_indirect_is_program ? 1 : 0); pins.RW = 0; pins.Addr = bus;
        pins.UDS = 0; pins.LDS = 1; // LDS byte @ ea
        break;
    }

    case UOP_EA_EXT1_IND_MRD_CAP0: {
        ea_ext1_indirect_ptr = (static_cast<u32>(pins.D) & 0xFF) << 24; // piece 1 -> bits 31:24
        pins.DTACK = pins.VPA = pins.VMA = 0; pins.AS = 0; pins.LDS = pins.UDS = 0;
        const u32 bus = (state.op[0].addr + 1) & cpu_traits<cpukind>::address_mask;
        state.bus_cycle.addr = bus;
        pins.FC = MAKE_FC(ea_ext1_indirect_is_program ? 1 : 0); pins.RW = 0; pins.Addr = bus;
        pins.UDS = 1; pins.LDS = 1; // word @ ea+1
        break;
    }

    case UOP_EA_EXT1_IND_MRD_CAP1: {
        ea_ext1_indirect_ptr |= (static_cast<u32>(pins.D) & 0xFFFF) << 8; // piece 2 -> bits 23:8
        pins.DTACK = pins.VPA = pins.VMA = 0; pins.AS = 0; pins.LDS = pins.UDS = 0;
        const u32 bus = (state.op[0].addr + 3) & cpu_traits<cpukind>::address_mask;
        state.bus_cycle.addr = bus;
        pins.FC = MAKE_FC(ea_ext1_indirect_is_program ? 1 : 0); pins.RW = 0; pins.Addr = bus;
        pins.UDS = 1; pins.LDS = 0; // UDS byte @ ea+3
        break;
    }

    case UOP_EA_EXT1_IND_MRD_APPLY: {
        ea_ext1_indirect_ptr |= (static_cast<u32>(pins.D) >> 8) & 0xFF; // piece 3 -> bits 7:0
        pins.DTACK = pins.VPA = pins.VMA = 0; pins.AS = 0; pins.LDS = pins.UDS = 0;
        const bool deferred = (ea_ext1_iis & 4) != 0;
        state.op[0].addr = ea_ext1_indirect_ptr + (deferred ? ea_ext1_index_val : 0) + ea_ext1_indirect_scratch;
        if (ea_ext1_indirect_early_redirect) {
            ea_ext1_indirect_early_redirect = false;
            prefetch_stage_program_fetch();
        }
        uop_pc = ea_ext1_indirect_return_pc;
        break;
    }

    case UOP_EA_EXT1_PRESHIFT_PF1:
        pins.AS = 1;
        break;

    case UOP_EA_EXT1_PRESHIFT_PF2:
        sample_interrupts();
        if (!pins.DTACK) uop_pc--;
        break;

    case UOP_EA_EXT1_PRESHIFT_DONE:
        prefetch_complete_shift_from_pins();
        uop_pc = ea_ext1_preshift_target;
        break;
