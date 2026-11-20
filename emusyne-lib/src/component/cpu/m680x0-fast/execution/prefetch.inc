    case UOP_PF0:
        if (ea_ext1_refill_rewind) {
            ea_ext1_refill_rewind = false;
            regs.PC -= 2;
            ea_ext1_bd_return_pc = uop_pc - 1;
            uop_pc = SEQ_REFILL_REWIND;
            break;
        }
        if (u.a == 1) movem_mask_pf_suppress = true;
        if (u.a == 2) regs.PC -= 2;
        if (u.a == 3) regs.PC -= 4;
        if (u.a == 4) ea_ext1_indirect_pf_suppress = false;
        prefetch_stage_program_fetch();
        break;

    case UOP_PF1:
        if (ea_ext1_refill_rewind) {
            ea_ext1_refill_rewind = false;
            regs.PC -= 2;
            ea_ext1_bd_return_pc = uop_pc - 1;
            uop_pc = SEQ_REFILL_REWIND;
            break;
        }
        if (ea_ext1_pf_suppress) {
            ea_ext1_pf_suppress = false;
            pins.DTACK = 1;
            break;
        }
        if (rtd_disp_pf_suppress) {
            rtd_disp_pf_suppress = false;
            pins.DTACK = 1;
            break;
        }
        if (movem_mask_pf_suppress) {
            movem_mask_pf_suppress = false;
            pins.DTACK = 1;
            break;
        }
        if (ea_ext1_indirect_pf_suppress) {
            ea_ext1_indirect_pf_suppress = false;
            pins.D = ea_ext1_indirect_pf_fake_value;
            pins.DTACK = 1;
            ea_ext1_refill_rewind = true;
            break;
        }
        if ((u.a == 1) && branch_pf2_suppress) {
            branch_pf2_suppress = false;
            pins.D = branch_pf2_fake_value;
            pins.DTACK = 1;
            break;
        }
        pins.AS = 1;
        break;

    case UOP_PF2:
        sample_interrupts();
        if (!pins.DTACK) uop_pc--;
        break;

    case UOP_PF3:
        prefetch_latch_bus_word_from_pins();
        break;

    case UOP_WAIT:
        break;

    case UOP_WAIT_DYN:
        if (--waits > 0) uop_pc--;
        break;
