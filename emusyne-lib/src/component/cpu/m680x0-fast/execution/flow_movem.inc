    case UOP_BRA: {
        // 68020+ BRA.L: displacement byte 0xFF
        if constexpr (cpukind >= M68K_M68020) {
            if ((ins->ea[0].reg == 0xFF) && !branch_long_ready) {
                branch_return_pc = uop_pc - 1;
                uop_pc = SEQ_BRANCH_LONG;
                break;
            }
        }
        u32 cnt;
        bool long_disp = false;
        if constexpr (cpukind >= M68K_M68020) {
            if (branch_long_ready) { cnt = branch_long_disp; branch_long_ready = false; long_disp = true; }
            else {
                cnt = static_cast<u32>(static_cast<i32>(static_cast<i8>(ins->ea[0].reg & 0xFF)));
                if (cnt == 0) cnt = static_cast<u32>(static_cast<i32>(static_cast<i16>(regs.IRC & 0xFFFF)));
            }
        } else {
            cnt = static_cast<u32>(static_cast<i32>(static_cast<i8>(ins->ea[0].reg & 0xFF)));
            if (cnt == 0) cnt = static_cast<u32>(static_cast<i32>(static_cast<i16>(regs.IRC & 0xFFFF)));
        }
        const u32 target = long_disp ? (regs.PC - 4 + cnt) : (regs.PC - 2 + cnt);
        // Real 68000-family hardware requires every instruction FETCH to be word-aligned, unlike
        // data accesses, which 68020+ relaxed: an odd branch target always faults, on every
        // generation.
        if (target & 1) { exc_policy::enter_address_error(*this, target, 0, true, 1); break; }
        if constexpr (cpukind >= M68K_M68010) {
            if (!long_disp && (ins->ea[0].reg & 0xFF) != 0 && (target & cpu_traits<cpukind>::address_mask) == (last_decode_pc & cpu_traits<cpukind>::address_mask)) {
                regs.PC = target;
                uop_pc = SEQ_BRANCH_SELFLOOP;
                break;
            }
        }
        if constexpr (cpukind >= M68K_M68010) {
            if (!long_disp && (ins->ea[0].reg & 0xFF) != 0) {
                const u32 second_word_addr = (target + 2) & cpu_traits<cpukind>::address_mask;
                if (second_word_addr == (last_decode_pc & cpu_traits<cpukind>::address_mask)) {
                    branch_pf2_suppress = true;
                    branch_pf2_fake_value = static_cast<u16>(regs.IR & 0xFFFF);
                } else if (second_word_addr == ((last_decode_pc + 2) & cpu_traits<cpukind>::address_mask)) {
                    branch_pf2_suppress = true;
                    branch_pf2_fake_value = static_cast<u16>(regs.IRC & 0xFFFF);
                }
            }
        }
        regs.PC = target;
        regs.IPC -= 2;
        waits = 1;
        pf_count = 2;
        break;
    }

    case UOP_BCC: {
        bool taken = cc_condition(ins); // FBcc: FPSR predicate
        // 68020+ Bcc.L, displacement byte 0xFF: the NOT-TAKEN path never reads the displacement
        // words at all; the two bus reads seen for a not-taken Bcc.L are the standard
        // post-instruction prefetch-queue refill, 2 words, starting one word further out.
        if constexpr (cpukind >= M68K_M68020) {
            // FBcc.L always consumes its displacement words.
            const bool fbcc_long = (cpukind == M68K_M68040) && ins->family == M68x::FAM_FBCC;
            if ((taken || fbcc_long) && (ins->ea[1].reg == 0xFF) && !branch_long_ready) {
                branch_return_pc = uop_pc - 1;
                uop_pc = SEQ_BRANCH_LONG;
                break;
            }
        }
        if constexpr (cpu_traits<cpukind>::table_timing) {
            if (cpukind == M68K_M68040 && ins->family >= M68x::FAM_FBCC) pending_cycle_charge += 7;
        }
        bool long_disp = false;
        if constexpr (cpukind >= M68K_M68020) {
            if (branch_long_ready) { long_disp = true; branch_long_ready = false; }
            if constexpr (cpukind == M68K_M68040) {
                if (!taken && long_disp && ins->family == M68x::FAM_FBCC) {
                    taken = true;
                    branch_long_disp = 4;
                }
            }
        }
        const bool byte0xff = (cpukind >= M68K_M68020) && (ins->ea[1].reg == 0xFF);
        if constexpr (cpu_traits<cpukind>::table_timing) {
            if (!taken && !byte0xff && (ins->ea[1].reg & 0xFF) != 0)
                pending_cycle_charge += cpu_traits<cpukind>::cyc_bcc_notake_b;
        }
        if (taken) {
            u32 cnt;
            if (long_disp) cnt = branch_long_disp;
            else {
                cnt = static_cast<u32>(static_cast<i32>(static_cast<i8>(ins->ea[1].reg & 0xFF)));
                if (cnt == 0) cnt = static_cast<u32>(static_cast<i32>(static_cast<i16>(regs.IRC & 0xFFFF)));
            }
            const u32 target = long_disp ? (regs.PC - 4 + cnt) : (regs.PC - 2 + cnt);
            const bool fbcc = (cpukind == M68K_M68040) && ins->family == M68x::FAM_FBCC;
            if ((target & 1) && !fbcc) { exc_policy::enter_address_error(*this, target, 0, true, 1); break; }
            if constexpr (cpukind >= M68K_M68010) {
                if (!long_disp && (ins->ea[1].reg & 0xFF) != 0 && (target & cpu_traits<cpukind>::address_mask) == (last_decode_pc & cpu_traits<cpukind>::address_mask)) {
                    regs.PC = target;
                    uop_pc = SEQ_BRANCH_SELFLOOP;
                    break;
                }
            }
            if constexpr (cpukind >= M68K_M68010) {
                if (!long_disp && (ins->ea[1].reg & 0xFF) != 0) {
                    const u32 second_word_addr = (target + 2) & cpu_traits<cpukind>::address_mask;
                    if (second_word_addr == (last_decode_pc & cpu_traits<cpukind>::address_mask)) {
                        branch_pf2_suppress = true;
                        branch_pf2_fake_value = static_cast<u16>(regs.IR & 0xFFFF);
                    } else if (second_word_addr == ((last_decode_pc + 2) & cpu_traits<cpukind>::address_mask)) {
                        branch_pf2_suppress = true;
                        branch_pf2_fake_value = static_cast<u16>(regs.IRC & 0xFFFF);
                    }
                }
            }
            regs.IPC -= 2;
            regs.PC = target;
            waits = 1;
            pf_count = 2;
        } else {
            if (byte0xff) prefetch_advance_consumed_word();
            regs.IPC -= (byte0xff || ins->ea[1].reg == 0) ? 4 : 2;
            waits = 3;
            pf_count = (byte0xff || ins->ea[1].reg == 0) ? 2 : 1;
        }
        break;
    }

    case UOP_PF3_MOVEM:
        prefetch_complete_shift_from_pins();
        state.op[1].val = regs.IR & 0xFFFF;
        state.op[1].addr = 0;
        if (u.a) state.op[0].addr = regs.A[ins->ea[0].reg];
        break;

    case UOP_MOVEM_STEP: {
        u32 mask = state.op[1].val, pos = state.op[1].addr;
        while (pos < 16 && !(mask & (1u << pos))) pos++;
        if (pos >= 16) {
            state.op[1].addr = pos;
            if (u.a == 0) {
                movem_writeback_pf0();
                uop_pc += u.c;
            } else if (u.b == 1) {
                // 68010+: real hardware doesn't perform the dummy read for this EA family.
                regs.PC -= 2;
                movem_writeback_pf0();
                uop_pc += u.c + 4;
            } else if (u.b == 2) {
                // A dummy read after the last register transfer is real, verified 68000 hardware
                // behavior.
                movem_writeback_pf0();
                uop_pc += u.c + 4;
            } else {
                movem_dummy_rd0();
                uop_pc += u.c;
            }
            break;
        }
        const bool predec = (ins->ea[0].kind == M68x::AM_address_register_indirect_with_predecrement);
        const u32 sz = ins->sz;
        if constexpr (cpu_traits<cpukind>::table_timing) {
            const i64 per_reg = static_cast<i64>(1) << (sz == 2 ? cpu_traits<cpukind>::cyc_movem_w
                                                                : cpu_traits<cpukind>::cyc_movem_l);
            pending_cycle_charge += per_reg;
            dyn_cycle_extra += per_reg;
        }
        if (predec) state.op[0].addr -= sz;
        const u32 index = predec ? (15 - pos) : pos;
        state.instruction.temp = index;
        state.op[1].addr = pos + 1;
        const u32 base = state.op[0].addr;
        const u32 waddr = (sz == 2 || !predec) ? base : base + 2;
        const bool prog = (ins->ea[0].kind == M68x::AM_program_counter_with_displacement
                        || ins->ea[0].kind == M68x::AM_program_counter_with_index);
        if ((waddr & 1) && cpu_policy::strict_data_alignment) { exc_policy::enter_address_error(*this, waddr, (u.a == 0) ? 1 : 0, prog, 0, 0, 0); exc.pc = regs.PC; break; }
        // 68020+ MOVEM.l WRITE to an odd element base: a misaligned long, byte@base + word@base+1
        // + byte@base+3.
        if constexpr (cpukind >= M68K_M68020) {
            if (u.a == 1 && sz == 4 && (base & 1)) {
                misalign_ea = base; misalign_prog = prog ? 1 : 0; misalign_acc = 0;
                movem_step_pc = static_cast<u16>(uop_pc - 1);
                state.bus_cycle.addr = (base & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.FC = MAKE_FC(prog ? 1 : 0); pins.RW = 0;
                pins.Addr = (base & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.UDS = 0; pins.LDS = 1; // LDS byte@base
                uop_pc = SEQ_MOVEM_MRD_READ;
                break;
            }
            const bool do_misalign = (base & 1) && (u.a == 0 ? (sz == 4 || sz == 2) : (sz == 2));
            if (do_misalign) {
                misalign_ea = base; misalign_prog = prog ? 1 : 0;
                state.bus_cycle.addr = (base & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.FC = MAKE_FC(prog ? 1 : 0);
                pins.Addr = (base & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.UDS = 0; pins.LDS = 1; // LDS byte@base
                if (u.a == 0) {
                    const u32 v = index < 8 ? regs.D[index] : regs.A[index - 8];
                    misalign_acc = v; pins.RW = 1;
                    if (sz == 4) { misalign_step = 3; misalign_is_long = 1; misalign_skip = 3; pins.D = static_cast<u16>((v >> 24) & 0xFF); }
                    else { misalign_step = 2; misalign_is_long = 0; pins.D = static_cast<u16>((v >> 8) & 0xFF); }
                } else {
                    misalign_step = 2; misalign_is_long = 0; misalign_acc = 0; pins.RW = 0;
                }
                break;
            }
        }
        state.bus_cycle.addr = waddr & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(prog ? 1 : 0); pins.Addr = waddr & cpu_traits<cpukind>::address_mask; pins.UDS = pins.LDS = 1;
        if (u.a == 0) {
            pins.RW = 1;
            const u32 v = index < 8 ? regs.D[index] : regs.A[index - 8];
            pins.D = (sz == 2) ? static_cast<u16>(v) : (!predec ? static_cast<u16>(v >> 16) : static_cast<u16>(v));
        } else pins.RW = 0;
        break;
    }

    case UOP_MOVEM_WORD2: {
        const bool predec = (ins->ea[0].kind == M68x::AM_address_register_indirect_with_predecrement);
        const u32 base = state.op[0].addr;
        const u32 waddr = (!predec) ? base + 2 : base;
        const bool prog = (ins->ea[0].kind == M68x::AM_program_counter_with_displacement
                        || ins->ea[0].kind == M68x::AM_program_counter_with_index);
        state.bus_cycle.addr = waddr & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(prog ? 1 : 0); pins.Addr = waddr & cpu_traits<cpukind>::address_mask; pins.UDS = pins.LDS = 1;
        if (u.a == 0) {
            pins.RW = 1;
            const u32 index = state.instruction.temp;
            const u32 v = index < 8 ? regs.D[index] : regs.A[index - 8];
            pins.D = (!predec) ? static_cast<u16>(v) : static_cast<u16>(v >> 16);
        } else {
            pins.RW = 0;
            state.instruction.temp2 = pins.D & 0xFFFF;
        }
        break;
    }

    case UOP_MOVEM_T3_AFTER: {
        bool misaligned_word_read_done = false;
        if (misalign_step == 2) {
            state.bus_cycle.addr = (misalign_ea + 1) & cpu_traits<cpukind>::address_mask;
            pins.FC = MAKE_FC(misalign_prog ? 1 : 0);
            pins.Addr = (misalign_ea + 1) & cpu_traits<cpukind>::address_mask;
            pins.UDS = 1; pins.LDS = 0;
            if (u.a == 0) { pins.RW = 1; pins.D = static_cast<u16>((misalign_acc & 0xFF) << 8); }
            else { pins.RW = 0; misalign_acc = (pins.D & 0xFF) << 8; } // LDS byte@base = high byte
            misalign_step = 1; pins.DTACK = 0;
            uop_pc -= 3; break;
        }
        if (misalign_step == 1) {
            if (u.a == 1) { misalign_acc |= (pins.D >> 8) & 0xFF; misaligned_word_read_done = true; } // UDS byte@base+1 = low byte
            misalign_step = 0;
        }
        bus_deassert();
        const u32 sz = ins->sz;
        if (u.a == 1) {
            const u32 index = state.instruction.temp;
            const u32 v = misaligned_word_read_done
                            ? static_cast<u32>(static_cast<i32>(static_cast<i16>(misalign_acc & 0xFFFF)))
                        : (sz == 2) ? static_cast<u32>(static_cast<i32>(static_cast<i16>(pins.D & 0xFFFF)))
                                    : ((state.instruction.temp2 << 16) | (pins.D & 0xFFFF));
            if (index < 8) regs.D[index] = v; else regs.A[index - 8] = v;
        }
        const bool predec = (ins->ea[0].kind == M68x::AM_address_register_indirect_with_predecrement);
        if (!predec) state.op[0].addr += sz;
        uop_pc -= u.b;
        break;
    }

    case UOP_MOVEM_WRITEBACK:
        movem_writeback_pf0();
        break;

    // MOVEM.l READ misaligned long: LDS byte@base -> bits 31:24.
    case UOP_MOVEM_MRD_CAP0: {
        misalign_acc = (static_cast<u32>(pins.D) & 0xFF) << 24;
        pins.DTACK = pins.VPA = pins.VMA = 0; pins.AS = 0; pins.LDS = pins.UDS = 0;
        const u32 a = (misalign_ea + 1) & cpu_traits<cpukind>::address_mask;
        state.bus_cycle.addr = a;
        pins.FC = MAKE_FC(misalign_prog ? 1 : 0); pins.RW = 0; pins.Addr = a; pins.UDS = 1; pins.LDS = 1;
        break;
    }

    // word@base+1 -> bits 23:8
    case UOP_MOVEM_MRD_CAP1: {
        misalign_acc |= (static_cast<u32>(pins.D) & 0xFFFF) << 8;
        pins.DTACK = pins.VPA = pins.VMA = 0; pins.AS = 0; pins.LDS = pins.UDS = 0;
        const u32 a = (misalign_ea + 3) & cpu_traits<cpukind>::address_mask;
        state.bus_cycle.addr = a;
        pins.FC = MAKE_FC(misalign_prog ? 1 : 0); pins.RW = 0; pins.Addr = a; pins.UDS = 1; pins.LDS = 0;
        break;
    }

    // UDS byte@base+3 -> bits 7:0
    case UOP_MOVEM_MRD_DONE: {
        misalign_acc |= (static_cast<u32>(pins.D) >> 8) & 0xFF;
        bus_deassert();
        const u32 index = state.instruction.temp;
        if (index < 8) regs.D[index] = misalign_acc; else regs.A[index - 8] = misalign_acc;
        // MOVEM.l READ is never predecrement.
        state.op[0].addr += ins->sz;
        uop_pc = movem_step_pc;
        break;
    }

    case UOP_DBCC_SETUP: {
        const u32 fall_pc = regs.PC;
        const bool cond = cc_condition(ins);
        if constexpr (cpu_traits<cpukind>::table_timing) {
            if (cpukind == M68K_M68040 && ins->family >= M68x::FAM_FBCC) pending_cycle_charge += 7;
        }
        if (cond) { waits = 3; pf_count = 2; break; }
        const u32 target = (regs.PC - 2) + static_cast<u32>(static_cast<i32>(static_cast<i16>(regs.IRC & 0xFFFF)));
        const u32 reg = ins->ea[1].reg;
        // Real 68000 silicon: the counter is decremented AFTER the branch target's odd-address
        // check, so an invalid target leaves the counter UNCHANGED.
        if constexpr (cpukind >= M68K_M68010) {
            const u32 cnt = (regs.D[reg] - 1) & 0xFFFF;
            regs.D[reg] = (regs.D[reg] & 0xFFFF0000u) | cnt;
            regs.PC = target; regs.IPC = target;
            if (target & 1) { exc_policy::enter_address_error(*this, target, 0, true, 1, 2); break; }
            if (cnt != 0xFFFF) {
                regs.PC = fall_pc; regs.IPC = fall_pc; state.op[1].val = target;
                waits = 1; uop_pc = SEQ_DBCC_TAKEN;
                // 68010 DBcc-taken is 10 cyc
                if constexpr (cpukind == M68K_M68010) pending_cycle_charge -= 2;
            }
            else {
                if constexpr (cpu_traits<cpukind>::table_timing)
                    pending_cycle_charge += cpu_traits<cpukind>::cyc_dbcc_f_exp;
                state.op[0].val = fall_pc; waits = 1; uop_pc += u.c;
            }
        } else {
            regs.PC = target; regs.IPC = target;
            if (target & 1) { exc_policy::enter_address_error(*this, target, 0, true, 1, 2); break; }
            const u32 cnt = (regs.D[reg] - 1) & 0xFFFF;
            regs.D[reg] = (regs.D[reg] & 0xFFFF0000u) | cnt;
            if (cnt != 0xFFFF) { waits = 1; pf_count = 2; uop_pc += u.b; }
            else {
                if constexpr (cpu_traits<cpukind>::table_timing)
                    pending_cycle_charge += cpu_traits<cpukind>::cyc_dbcc_f_exp;
                state.op[0].val = fall_pc; waits = 1; uop_pc += u.c;
            }
        }
        break;
    }

    case UOP_BSR_START: {
        // 68020+ BSR.L, displacement byte 0xFF: the return address is opcode_addr+6, past both
        // extension words.
        if constexpr (cpukind >= M68K_M68020) {
            if ((ins->ea[0].reg == 0xFF) && !branch_long_ready) {
                branch_return_pc = uop_pc - 1;
                uop_pc = SEQ_BRANCH_LONG;
                break;
            }
        }
        bool long_disp = false;
        u32 disp;
        if constexpr (cpukind >= M68K_M68020) {
            if (branch_long_ready) { long_disp = true; branch_long_ready = false; disp = branch_long_disp; }
            else {
                const bool byte_disp = (ins->ea[0].reg != 0);
                disp = byte_disp ? static_cast<u32>(static_cast<i32>(static_cast<i8>(ins->ea[0].reg & 0xFF)))
                                  : static_cast<u32>(static_cast<i32>(static_cast<i16>(regs.IRC & 0xFFFF)));
            }
        } else {
            const bool byte_disp = (ins->ea[0].reg != 0);
            disp = byte_disp ? static_cast<u32>(static_cast<i32>(static_cast<i8>(ins->ea[0].reg & 0xFF)))
                              : static_cast<u32>(static_cast<i32>(static_cast<i16>(regs.IRC & 0xFFFF)));
        }
        {
            const u32 target = long_disp ? (regs.PC - 4 + disp) : (regs.PC - 2 + disp);
            if constexpr (cpukind >= M68K_M68010) {
            if (!long_disp && (ins->ea[0].reg & 0xFF) != 0 && (target & cpu_traits<cpukind>::address_mask) == (last_decode_pc & cpu_traits<cpukind>::address_mask)) {
                bsr_selfloop_pending = true;
            } else
            if (!long_disp && (ins->ea[0].reg & 0xFF) != 0) {
                const u32 second_word_addr = (target + 2) & cpu_traits<cpukind>::address_mask;
                if (second_word_addr == (last_decode_pc & cpu_traits<cpukind>::address_mask)) {
                    branch_pf2_suppress = true;
                    branch_pf2_fake_value = static_cast<u16>(regs.IR & 0xFFFF);
                } else if (second_word_addr == ((last_decode_pc + 2) & cpu_traits<cpukind>::address_mask)) {
                    branch_pf2_suppress = true;
                    branch_pf2_fake_value = static_cast<u16>(regs.IRC & 0xFFFF);
                }
            }
            }
            state.op[0].val = target;
        }
        state.instruction.result = long_disp ? regs.PC
                                 : (ins->ea[0].reg != 0)          ? (regs.PC - 2) : regs.PC;
        waits = 1;
        break;
    }

    case UOP_BSR_PUSH: {
        regs.A[7] -= 4;
        const u32 sp = regs.A[7];
        if ((sp & 1) && cpu_policy::strict_data_alignment) { exc_policy::enter_address_error(*this, sp, 1, false); break; }
        state.op[1].addr = sp;
        state.bus_cycle.addr = sp & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 1; pins.Addr = sp & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1;
        pins.D = static_cast<u16>(state.instruction.result >> 16);
        break;
    }

    case UOP_JSR_ABSL_SETUP:
        state.op[0].addr = (regs.IRC & 0xFFFF) << 16;
        state.instruction.result = regs.PC + 2;
        prefetch_stage_program_fetch();
        break;

    case UOP_JSR_ABSL_ASM:
        state.op[0].addr |= (state.bus_cycle.data & 0xFFFF);
        regs.PC = state.op[0].addr;
        regs.IPC = regs.PC;
        if (regs.PC & 1) {
            // Push return address then fault; 68000: old order.
            if constexpr (cpukind >= M68K_M68010) uop_pc = SEQ_JSR_ODD_PUSH_FAULT;
            else exc_policy::enter_address_error(*this, regs.PC, 0, true, 0, 4);
            break;
        }
        prefetch_stage_program_fetch();
        break;

    case UOP_JSR_SETUP: {
        const auto &ea = ins->ea[0];
        u32 target, w = 0; bool an = false;
        if (ea.kind == M68x::AM_address_register_indirect) { target = regs.A[ea.reg]; w = 0; an = true; }
        else {
            const u32 ext = regs.IRC & 0xFFFF;
            const u32 disp16 = static_cast<u32>(static_cast<i32>(static_cast<i16>(ext)));
            const u32 disp8 = static_cast<u32>(static_cast<i32>(static_cast<i8>(ext & 0xFF)));
            u32 idx = (ext & 0x8000) ? regs.A[(ext >> 12) & 7] : regs.D[(ext >> 12) & 7];
            if (!(ext & 0x800)) idx = static_cast<u32>(static_cast<i32>(static_cast<i16>(idx & 0xFFFF)));
            switch (ea.kind) {
                case M68x::AM_absolute_short_data: target = disp16; w = 2; break;
                case M68x::AM_address_register_indirect_with_index: target = regs.A[ea.reg] + disp8 + idx; w = 6; break;
                case M68x::AM_program_counter_with_displacement: target = (regs.PC - 2) + disp16; w = 2; break;
                case M68x::AM_program_counter_with_index: target = (regs.PC - 2) + disp8 + idx; w = 6; break;
                default: target = regs.A[ea.reg] + disp16; w = 2; break;
            }
        }
        state.op[0].val = target;
        state.instruction.result = an ? (regs.PC - 2) : regs.PC;
        waits = w - 1;
        break;
    }

    case UOP_JMP_SETUP: {
        const auto &ea = ins->ea[0];
        u32 target, w = 0;
        if (ea.kind == M68x::AM_address_register_indirect) { target = regs.A[ea.reg]; w = 0; }
        else {
            const u32 ext = regs.IRC & 0xFFFF;
            const u32 disp16 = static_cast<u32>(static_cast<i32>(static_cast<i16>(ext)));
            const u32 disp8 = static_cast<u32>(static_cast<i32>(static_cast<i8>(ext & 0xFF)));
            u32 idx = (ext & 0x8000) ? regs.A[(ext >> 12) & 7] : regs.D[(ext >> 12) & 7];
            if (!(ext & 0x800)) idx = static_cast<u32>(static_cast<i32>(static_cast<i16>(idx & 0xFFFF)));
            switch (ea.kind) {
                case M68x::AM_absolute_short_data: target = disp16; w = 2; break;
                case M68x::AM_address_register_indirect_with_index: target = regs.A[ea.reg] + disp8 + idx; w = 6; break;
                case M68x::AM_program_counter_with_displacement: target = (regs.PC - 2) + disp16; w = 2; break;
                case M68x::AM_program_counter_with_index: target = (regs.PC - 2) + disp8 + idx; w = 6; break;
                default: target = regs.A[ea.reg] + disp16; w = 2; break;
            }
        }
        state.op[0].val = target;
        waits = w - 1;
        break;
    }

    case UOP_LINEA:
        uop_pc = LEGACY_SEQ;
        exc_policy::enter_line1010(*this);
        break;

    case UOP_LINEF:
        uop_pc = LEGACY_SEQ;
        exc_policy::enter_line1111(*this);
        break;

    case UOP_RTE_SR:
        state.op[0].addr = regs.A[7];
        regs.A[7] += 6;
        if ((state.op[0].addr & 1) && cpu_policy::strict_data_alignment) { exc_policy::enter_address_error(*this, state.op[0].addr, 0, false); break; }
        state.bus_cycle.addr = state.op[0].addr & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 0; pins.Addr = state.op[0].addr & cpu_traits<cpukind>::address_mask; pins.UDS = pins.LDS = 1;
        break;

    case UOP_RTE_SETSR:
        state.instruction.temp = pins.D & 0xFFFF;
        state.bus_cycle.addr = (state.op[0].addr + 2) & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 0; pins.Addr = (state.op[0].addr + 2) & cpu_traits<cpukind>::address_mask; pins.UDS = pins.LDS = 1;
        break;

    case UOP_RTE_PCHI:
        state.op[1].val = (pins.D & 0xFFFF) << 16;
        state.bus_cycle.addr = (state.op[0].addr + 4) & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 0; pins.Addr = (state.op[0].addr + 4) & cpu_traits<cpukind>::address_mask; pins.UDS = pins.LDS = 1;
        break;

    case UOP_RTS_POP:
        state.op[0].addr = regs.A[7];
        regs.A[7] += 4;
        if ((state.op[0].addr & 1) && cpu_policy::strict_data_alignment) { exc_policy::enter_address_error(*this, state.op[0].addr, 0, false); break; }
        state.bus_cycle.addr = state.op[0].addr & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 0; pins.Addr = state.op[0].addr & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1;
        break;

    case UOP_RTR_CCR:
        state.op[0].addr = regs.A[7];
        regs.A[7] += 2;
        state.bus_cycle.addr = state.op[0].addr & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 0; pins.Addr = state.op[0].addr & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1;
        break;
