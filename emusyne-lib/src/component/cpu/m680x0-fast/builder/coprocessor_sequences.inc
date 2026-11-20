template<M68x_kinds cpukind>
void core<cpukind>::build_coprocessor_sequences()
{
    core<cpukind> &cpu = *this;
    if constexpr (cpukind == M68K_M68040) {
        // 68040 FPU 0xF200-0xF23F: the extension word's R/M bit selects a memory source; a register
        // source or FMOVECR never consults the EA. Both that choice and the read width come from the
        // extension word.
        static const M68x::address_modes fpgen_read_kinds[10] = {
            M68x::AM_address_register_indirect,
            M68x::AM_address_register_indirect_with_postincrement,
            M68x::AM_address_register_indirect_with_predecrement,
            M68x::AM_address_register_indirect_with_displacement,
            M68x::AM_address_register_indirect_with_index,
            M68x::AM_absolute_short_data,
            M68x::AM_absolute_long_data,
            M68x::AM_program_counter_with_displacement,
            M68x::AM_program_counter_with_index,
            M68x::AM_immediate,
        };
        for (u32 g = 0; g < 10; g++) {
            for (u32 w = 0; w < 3; w++) {
                const u8 sz = (w == 0) ? 1u : (w == 1) ? 2u : 4u;
                u16 start = push_uop(cpu, UOP_PF1);
                push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                if (fpgen_read_kinds[g] == M68x::AM_immediate) {
                    // Byte and word widths both consume a single 16-bit immediate word; only
                    // Long/Single needs the two-word chain.
                    if (sz == 4) {
                        push_uop(cpu, UOP_FETCH_IMM_HI);
                        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                        push_uop(cpu, UOP_FETCH_IMM_LO);
                        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                    } else {
                        push_uop(cpu, UOP_FETCH_IMM);
                        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                    }
                } else {
                    emit_ea_read(cpu, fpgen_read_kinds[g], sz, 0);
                    if (g == 1 && sz == 1) push_uop(cpu, UOP_FPGEN_A7_FIX);
                }
                push_uop(cpu, UOP_FPGEN_JOIN);
                cpu.SEQ_FPGEN_RD[g][w] = start;
            }
        }
        for (u32 g = 0; g < 10; g++) {
            for (u32 c = 0; c < 3; c++) {
                cpu.SEQ_FPGEN_CTRL_RD[g][c] =
                    build_fpgen_ctrl_read(cpu, fpgen_read_kinds[g], static_cast<u8>(c + 1));
            }
        }

        static const M68x::address_modes fpgen_write_kinds[7] = {
            M68x::AM_address_register_indirect,
            M68x::AM_address_register_indirect_with_postincrement,
            M68x::AM_address_register_indirect_with_predecrement,
            M68x::AM_address_register_indirect_with_displacement,
            M68x::AM_address_register_indirect_with_index,
            M68x::AM_absolute_long_data,
            M68x::AM_program_counter_with_displacement,
        };
        for (u32 g = 0; g < 7; g++) {
            for (u32 w = 0; w < 3; w++) {
                const u8 sz = (w == 0) ? 1u : (w == 1) ? 2u : 4u;
                for (u32 c = 0; c < 3; c++)
                    cpu.SEQ_FPGEN_WR[g][w][c] = build_fpgen_write(cpu, fpgen_write_kinds[g], sz, static_cast<u8>(c + 1));
            }
            for (u32 f = 0; f < 3; f++)
                cpu.SEQ_FPGEN_WR_WIDE[g][f] = build_fpgen_wide_write(cpu, fpgen_write_kinds[g], f);
        }

        // FMOVEM FP data registers: subop 6/7
        {
            static const M68x::address_modes fpe_loop_kinds[5] = {
                M68x::AM_address_register_indirect,
                M68x::AM_address_register_indirect_with_postincrement,
                M68x::AM_address_register_indirect_with_predecrement,
                M68x::AM_address_register_indirect_with_displacement,
                M68x::AM_immediate,
            };
            static const M68x::address_modes fpe_unroll_kinds[4] = {
                M68x::AM_address_register_indirect_with_index,
                M68x::AM_absolute_long_data,
                M68x::AM_program_counter_with_displacement,
                M68x::AM_program_counter_with_index,
            };
            for (u32 d = 0; d < 2; d++) {
                for (u32 g = 0; g < 5; g++) {
                    if (d == 1 && g == 4) continue;
                    cpu.SEQ_FPGEN_FPE_LOOP[d][g] = build_fpgen_fpe_loop(cpu, fpe_loop_kinds[g], static_cast<u8>(g), d == 1);
                }
                for (u32 g = 0; g < 4; g++) {
                    if (d == 1 && g != 1) continue;
                    for (u32 c = 0; c < 9; c++)
                        cpu.SEQ_FPGEN_FPE_UNROLL[d][g][c] = build_fpgen_fpe_unroll(cpu, fpe_unroll_kinds[g], static_cast<u8>(c), d == 1);
                }
            }
        }

        static const M68x::address_modes fpgen_wide_kinds[3] = {
            M68x::AM_address_register_indirect,
            M68x::AM_address_register_indirect_with_postincrement,
            M68x::AM_address_register_indirect_with_predecrement,
        };
        for (u32 k = 0; k < 3; k++)
            for (u32 f = 0; f < 3; f++)
                cpu.SEQ_FPGEN_RD_WIDE[k][f] = build_fpgen_wide_read(cpu, fpgen_wide_kinds[k], f);

        static const M68x::address_modes fpgen_wide_at_kinds[6] = {
            M68x::AM_address_register_indirect_with_displacement,
            M68x::AM_address_register_indirect_with_index,
            M68x::AM_absolute_short_data,
            M68x::AM_absolute_long_data,
            M68x::AM_program_counter_with_displacement,
            M68x::AM_program_counter_with_index,
        };
        for (u32 k = 0; k < 6; k++)
            for (u32 f = 0; f < 3; f++)
                cpu.SEQ_FPGEN_RD_WIDE_AT[k][f] = build_fpgen_wide_read_at(cpu, fpgen_wide_at_kinds[k], f);

        u16 seq = push_uop(cpu, UOP_FPGEN_EXT);
        push_uop(cpu, UOP_FPGEN_DISPATCH);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        cpu.SEQ_FPGEN_EXEC = push_uop(cpu, UOP_FPGEN_EXEC);
        push_pf_tail_no_write(cpu);

        for (u32 opcode = 0; opcode < 65536; opcode++)
            if (decoded[opcode].family == FAM_FPGEN) opcode_seq[opcode] = seq;

        {
            u16 fb = push_uop(cpu, UOP_BCC); push_branch_tail(cpu);
            for (u32 opcode = 0; opcode < 65536; opcode++)
                if (decoded[opcode].family == FAM_FBCC) opcode_seq[opcode] = fb;
        }
        {
            u16 fs = push_uop(cpu, UOP_FPGEN_EXT);
            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, UOP_SCC_DR);
            push_pf_tail_write_dr_dyn(cpu);
            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family != FAM_FSCC) continue;
                if (d->ea[1].kind != M68x::AM_data_register_direct) continue;
                opcode_seq[opcode] = fs;
            }
        }
        {
            // Memory FScc is WRITE-ONLY.
            static const M68x::address_modes fscc_mem[] = {
                M68x::AM_address_register_indirect,
                M68x::AM_address_register_indirect_with_postincrement,
                M68x::AM_address_register_indirect_with_predecrement,
                M68x::AM_address_register_indirect_with_displacement,
                M68x::AM_absolute_short_data,
                M68x::AM_address_register_indirect_with_index,
                M68x::AM_absolute_long_data,
            };
            for (auto k1 : fscc_mem) {
                u16 fs = push_uop(cpu, UOP_FPGEN_EXT);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                if (is_indirect_family(k1)) {
                    push_uop(cpu, UOP_CLR_EA_SETUP, 1);
                    if (k1 == M68x::AM_address_register_indirect_with_predecrement) {
                        push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT);
                    }
                    push_uop(cpu, UOP_SCC_M);
                    push_rmw_tail(cpu, 1);
                } else if (k1 == M68x::AM_absolute_long_data) {
                    push_uop(cpu, UOP_EA_ABSL, 0, 0);
                    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3);
                    push_uop(cpu, UOP_EA_ABSL_LO, 1, 1);
                    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_ABSL_END);
                    push_uop(cpu, UOP_SCC_M);
                    push_rmw_tail(cpu, 1);
                } else {
                    const bool index_penalty = (k1 == M68x::AM_address_register_indirect_with_index);
                    push_uop(cpu, UOP_EA_EXT1, 0x02, 0, 1);
                    if (index_penalty) { push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT); }
                    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                    push_uop(cpu, UOP_SCC_M);
                    push_rmw_tail(cpu, 1);
                }
                for (u32 opcode = 0; opcode < 65536; opcode++) {
                    const M68x::ins_t *d = &decoded[opcode];
                    if (d->family != FAM_FSCC) continue;
                    if (d->ea[1].kind != k1) continue;
                    opcode_seq[opcode] = fs;
                }
            }
        }
        {
            u16 fd = push_uop(cpu, UOP_FPGEN_EXT);
            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, UOP_DBCC_SETUP, 0, 5, 10);
            push_uop(cpu, UOP_WAIT_DYN);
            push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_LOOP);
            push_uop(cpu, UOP_WAIT_DYN);
            push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_LOOP);
            push_uop(cpu, UOP_WAIT_DYN);
            push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, UOP_DBCC_FALL_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
            for (u32 opcode = 0; opcode < 65536; opcode++)
                if (decoded[opcode].family == FAM_FDBCC) opcode_seq[opcode] = fd;
        }
        {
            // FTRAPcc variants 0/1/2 = word/long/no operand, all after the predicate word.
            u16 fseq[3];
            fseq[0] = push_uop(cpu, UOP_FPGEN_EXT);
            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, UOP_FETCH_IMM, 1);
            push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, UOP_TRAPCC_PF0);
            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_TRAPCC_PF3);

            fseq[1] = push_uop(cpu, UOP_FPGEN_EXT);
            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, UOP_FETCH_IMM_HI, 1);
            push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, UOP_FETCH_IMM_LO, 1);
            push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, UOP_TRAPCC_PF0);
            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_TRAPCC_PF3);

            fseq[2] = push_uop(cpu, UOP_FPGEN_EXT);
            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, UOP_TRAPCC_PF0);
            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_TRAPCC_PF3);

            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family != FAM_FTRAPCC) continue;
                opcode_seq[opcode] = fseq[d->variant];
            }
        }
    }

    if constexpr (cpukind >= M68K_M68020) {
        cpu.SEQ_CHK_TRAP_REFILL[0] = push_uop(cpu, UOP_CHK_REFILL_SETUP);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_CHK_REFILL_END);
        push_uop(cpu, UOP_CHK_TRAP_ENTER);
        cpu.SEQ_CHK_TRAP_REFILL[1] = cpu.SEQ_CHK_TRAP_REFILL[0];

        cpu.SEQ_CHK2CMP2_TRAP_REFILL = push_uop(cpu, UOP_CHK2CMP2_REFILL_SETUP);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_CHK_REFILL_END);
        push_uop(cpu, UOP_CHK2CMP2_TRAP_ENTER);
    }

    if constexpr (cpukind == M68K_M68040) {
        // MOVE16: the 16-byte line moves. Reg-reg consumes the Ay ext word; abs-long forms 0-3,
        // the 32-bit operand.
        u16 m16_seq[5];
        for (u32 form = 0; form < 5; form++) {
            if (form == 4) {
                m16_seq[form] = push_uop(cpu, UOP_MOVE16_SETUP, 4);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            } else {
                m16_seq[form] = push_uop(cpu, UOP_EA_ABSL, 0, 0);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3);
                push_uop(cpu, UOP_EA_ABSL_LO, 0, 0);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_ABSL_END);
                push_uop(cpu, UOP_MOVE16_SETUP, static_cast<u8>(form));
            }
            for (u8 k = 0; k < 8; k++) {
                push_uop(cpu, UOP_MOVE16_RD_AT, k);
                push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
                push_uop(cpu, UOP_MOVE16_RD_CAP, k);
            }
            for (u8 k = 0; k < 8; k++) {
                push_uop(cpu, UOP_MOVE16_WR_AT, k);
                push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
            }
            push_uop(cpu, UOP_PF0);
            push_pf_tail_no_write(cpu);
        }
        for (u32 opcode = 0; opcode < 65536; opcode++)
            if (decoded[opcode].family == FAM_MOVE16) opcode_seq[opcode] = m16_seq[decoded[opcode].variant];
    }

    if constexpr (cpukind == M68K_M68040) {
        // CINV/CPUSH: supervisor-only cache maintenance
        u16 seq = push_uop(cpu, UOP_PF0);
        push_pf_tail_no_write(cpu);
        for (u32 opcode = 0; opcode < 65536; opcode++)
            if (decoded[opcode].family == FAM_CACHE040) { opcode_seq[opcode] = seq; opcode_priv[opcode] = 1; }
    }

}
