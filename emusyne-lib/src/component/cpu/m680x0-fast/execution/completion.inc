    case UOP_PF3_SHIFT:
        prefetch_complete_shift_from_pins();
        break;

    case UOP_PF3_DONE:
        prefetch_complete_shift_from_pins();
        end_instruction<do_debug>();
        break;

    case UOP_PF3_DONE_HALT:
        prefetch_complete_shift_from_pins();
        halted = 1;
        uop_pc = SEQ_STOPPED;
        break;

    case UOP_PF3_DONE_WR:
        prefetch_latch_bus_word_from_pins();
        set_dr(ins->ea[1].reg, state.instruction.result, ins->sz);
        prefetch_commit_latched_word();
        end_instruction<do_debug>();
        break;

    case UOP_PF3_LOOP:
        prefetch_complete_shift_from_pins();
        if (branch_pf2_suppress) { uop_pc = SEQ_BRANCH_PF2_SUPPRESS; break; }
        if (--pf_count > 0) { uop_pc -= 4; break; }
        end_instruction<do_debug>();
        break;

    case UOP_WR3_END:
        if (misalign_step == 2) {
            misalign_step = 1;
            state.bus_cycle.addr = (misalign_ea + 1) & cpu_traits<cpukind>::address_mask;
            pins.FC = MAKE_FC(misalign_prog ? 1 : 0); pins.RW = 1;
            pins.Addr = (misalign_ea + 1) & cpu_traits<cpukind>::address_mask;
            pins.UDS = 1; pins.LDS = 0; pins.D = static_cast<u16>((misalign_acc & 0xFF) << 8);
            pins.DTACK = 0;
            uop_pc -= 3; break;
        }
        if (misalign_step == 1) misalign_step = 0;
        pins.DTACK = pins.VPA = pins.VMA = 0;
        pins.AS = 0;
        pins.LDS = pins.UDS = 0;
        // RMW whose destination overlaps the IRC word: real-68000 order is refill first.
        if constexpr (cpukind >= M68K_M68020) {
            if ((state.op[0].addr & 0xFFFFFE) == ((regs.PC - 2) & 0xFFFFFE)) {
                if (ins->sz == 4) regs.IRC = (state.instruction.result >> 16) & 0xFFFF;
                else if (ins->sz == 2) regs.IRC = state.instruction.result & 0xFFFF;
            }
        }
        end_instruction<do_debug>();
        break;

    case UOP_WAIT_DONE:
        prefetch_commit_latched_word();
        end_instruction<do_debug>();
        break;

    case UOP_WAIT_DONE_WR:
        set_dr(ins->ea[1].reg, state.instruction.result, ins->sz);
        prefetch_commit_latched_word();
        end_instruction<do_debug>();
        break;

    case UOP_WAIT_DYN_DONE:
        if (--waits > 0) { uop_pc--; break; }
        prefetch_commit_latched_word();
        end_instruction<do_debug>();
        break;

    case UOP_WAIT_DYN_DONE_WR:
        if (--waits > 0) { uop_pc--; break; }
        set_dr(ins->ea[1].reg, state.instruction.result, ins->sz);
        prefetch_commit_latched_word();
        end_instruction<do_debug>();
        break;

    case UOP_JMP_GO_PF0:
    case UOP_BSR_JUMP_PF0: {
        if constexpr (cpukind >= M68K_M68020) {
            if (ins->family == FAM_JMP && (state.op[0].val & cpu_traits<cpukind>::address_mask) == ((regs.PC - 2) & cpu_traits<cpukind>::address_mask)) {
                branch_pf2_suppress = true;
                branch_pf2_fake_value = static_cast<u16>(regs.IRC & 0xFFFF);
            }
        }
        // JMP/BSR: real hardware always faults on an odd instruction-fetch target.
        regs.PC = state.op[0].val;
        regs.IPC = regs.PC;
        if (regs.PC & 1) {
            exc_policy::enter_address_error(*this, regs.PC, 0, true);
            // 68000 only: trigger_address_error's cpukind==M68K_M68000 branch always uses the
            // generic last_decode_pc-based exc.pc formula (correct for every OTHER 68000 fault
            // site) -- but BSR's own real-hardware/MAME-sourced frame needs exc.pc == the
            // computed target itself here, same as every non-68000 cpukind already gets via
            // trigger_address_error's `program` branch. Restores a 68000-only override this
            // shared JMP/BSR uop always had (previously threaded through an `is_bsr` flag that
            // also, incorrectly, skipped the whole fault for BSR on cpukind!=M68K_M68000 -- see
            // this case's own header comment for why that skip was removed).
            if constexpr (cpukind == M68K_M68000) { if (ins->family == FAM_BSR) exc.pc = regs.PC; }
            break;
        }
        if (bsr_selfloop_pending) {
            bsr_selfloop_pending = false;
            uop_pc = SEQ_BRANCH_SELFLOOP;
            break;
        }
        pf_count = 2;
        pf0_pins();
        break;
    }

    // 68010+ RTD: identical to RTS's opcode-word semantics, but a 16-bit displacement
    // extension word follows the opcode and gets added to A7 once the return PC is popped.
