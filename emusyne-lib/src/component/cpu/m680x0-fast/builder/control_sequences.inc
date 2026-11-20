template<M68x_kinds cpukind>
void core<cpukind>::build_control_sequences()
{
    core<cpukind> &cpu = *this;
    {
        u16 bra = push_uop(cpu, UOP_BRA); push_branch_tail(cpu);
        u16 bcc = push_uop(cpu, UOP_BCC); push_branch_tail(cpu);
        for (u32 opcode = 0; opcode < 65536; opcode++) {
            M68x::ins_family fn = decoded[opcode].family;
            if (fn == FAM_BRA) opcode_seq[opcode] = bra;
            else if (fn == FAM_BCC) opcode_seq[opcode] = bcc;
        }
    }

    {
        static const M68x::address_modes jmodes[] = {
            M68x::AM_address_register_indirect,
            M68x::AM_address_register_indirect_with_displacement,
            M68x::AM_absolute_short_data,
            M68x::AM_program_counter_with_displacement,
            M68x::AM_address_register_indirect_with_index,
            M68x::AM_program_counter_with_index,
        };
        for (auto k0 : jmodes) {
            u16 seq;
            const bool index = (k0 == M68x::AM_address_register_indirect_with_index
                             || k0 == M68x::AM_program_counter_with_index);
            if (k0 == M68x::AM_address_register_indirect) {
                seq = push_uop(cpu, UOP_JMP_AN_GO_PF0);
            } else if constexpr (cpukind >= M68K_M68020) {
                if (index) {
                    seq = push_uop(cpu, UOP_EA_EXT1, 1, 0);
                    push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT);
                    push_uop(cpu, UOP_JMP_RESOLVE_EA);
                    push_uop(cpu, UOP_JMP_EA_TO_TARGET);
                    // Same fall-through prefetch as the non-index path below (indexed JMP's brief-
                    // format ext-word fetch also lookahead-reads the fall-through word at PC).
                    push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                    push_uop(cpu, UOP_JMP_GO_PF0);
                } else {
                    // 020/040 JMP consumes its EA extension word via a real instruction fetch
                    // whose 1-word lookahead reads the fall-through word at PC, discarded by the
                    // jump, fc=program.
                    seq = push_uop(cpu, UOP_JMP_SETUP);
                    push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                    push_uop(cpu, UOP_WAIT_DYN);
                    push_uop(cpu, UOP_JMP_GO_PF0);
                }
            } else if constexpr (cpukind == M68K_M68010) {
                // 68010 also does the ext-word fall-through prefetch; only 68000 does not.
                seq = push_uop(cpu, UOP_JMP_SETUP);
                push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                push_uop(cpu, UOP_WAIT_DYN);
                push_uop(cpu, UOP_JMP_GO_PF0);
            } else {
                seq = push_uop(cpu, UOP_JMP_SETUP);
                push_uop(cpu, UOP_WAIT_DYN);
                push_uop(cpu, UOP_JMP_GO_PF0);
            }
            push_uop(cpu, UOP_PF1, 1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family != FAM_JMP) continue;
                if (d->ea[0].kind != k0) continue;
                opcode_seq[opcode] = seq;
            }
        }
        u16 seq = push_uop(cpu, UOP_EA_ABSL, 0, 0);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3);
        push_uop(cpu, UOP_JMP_ABSL_GO_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
        for (u32 opcode = 0; opcode < 65536; opcode++) {
            const M68x::ins_t *d = &decoded[opcode];
            if (d->family != FAM_JMP) continue;
            if (d->ea[0].kind != M68x::AM_absolute_long_data) continue;
            opcode_seq[opcode] = seq;
        }
    }

    {
        u16 a = push_uop(cpu, UOP_LINEA);
        u16 f = push_uop(cpu, UOP_LINEF);
        for (u32 opcode = 0; opcode < 65536; opcode++) {
            M68x::ins_family fn = decoded[opcode].family;
            if (fn == FAM_ALINE) opcode_seq[opcode] = a;
            else if (fn == FAM_FLINE) opcode_seq[opcode] = f;
        }
    }

    {
        // 68010+ RTE reads the extra leading format/vector word first.
        u16 seq;
        if constexpr (cpukind >= M68K_M68010) {
            // 010/020/040 RTE: read the frame's format word (+6) first, so an unrecognized frame
            // format-errors without ever reading SR/PC. The read pattern, peek@6, SR@0, PC@2,4, is
            // identical for every valid non-throwaway frame.
            seq = push_uop(cpu, UOP_RTE10_PEEK); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3, 2);
            cpu.SEQ_RTE010 = seq; // 020/040 format-1 throwaway re-enters for the next frame
            push_uop(cpu, UOP_RTE10_DISP); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3, 2);
            push_uop(cpu, UOP_RTE10_RDSR); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3, 2);
            push_uop(cpu, UOP_RTE10_RDPCHI); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3, 2);
            push_uop(cpu, UOP_RTE10_FIN); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        } else {
            seq = push_uop(cpu, UOP_RTE_SR); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3, 2);
            push_uop(cpu, UOP_RTE_SETSR); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3, 2);
            push_uop(cpu, UOP_RTE_PCHI); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3, 2);
            push_uop(cpu, UOP_RTE_PCLO_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        }
        push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
        for (u32 opcode = 0; opcode < 65536; opcode++)
            if (decoded[opcode].family == FAM_RTE) { opcode_seq[opcode] = seq; opcode_priv[opcode] = 1; }
    }

    {
        u16 seq = push_uop(cpu, UOP_RTS_POP);
        push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_HI);
        push_uop(cpu, UOP_RD_LO); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_LO);
        push_uop(cpu, UOP_JMP_GO_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
        for (u32 opcode = 0; opcode < 65536; opcode++)
            if (decoded[opcode].family == FAM_RTS) opcode_seq[opcode] = seq;
    }

    {
        // 68010+ RTD: fetch+consume the displacement extension word first (never matched
        // on a 68000-only instance -- decode never assigns FAM_RTD there, see decode.cpp),
        // then the same pop-and-jump shape as RTS but via UOP_RTD_JMP_PF0 (which also
        // applies the stashed displacement to A7).
        u16 seq = push_uop(cpu, UOP_RTD_FETCH_DISP);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_RTS_POP);
        push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_HI);
        push_uop(cpu, UOP_RD_LO); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_LO);
        push_uop(cpu, UOP_RTD_JMP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
        for (u32 opcode = 0; opcode < 65536; opcode++)
            if (decoded[opcode].family == FAM_RTD) opcode_seq[opcode] = seq;
    }

    {
        u16 seq = push_uop(cpu, UOP_RTR_CCR);
        push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_RTR);
        push_uop(cpu, UOP_RTS_POP);
        push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_HI);
        push_uop(cpu, UOP_RD_LO); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_LO);
        push_uop(cpu, UOP_JMP_GO_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
        for (u32 opcode = 0; opcode < 65536; opcode++)
            if (decoded[opcode].family == FAM_RTR) opcode_seq[opcode] = seq;
    }

    {
        static const M68x::address_modes jmodes[] = {
            M68x::AM_address_register_indirect,
            M68x::AM_address_register_indirect_with_displacement,
            M68x::AM_absolute_short_data,
            M68x::AM_program_counter_with_displacement,
            M68x::AM_address_register_indirect_with_index,
            M68x::AM_program_counter_with_index,
        };
        {
            u16 seq = push_uop(cpu, UOP_JSR_ABSL_SETUP);
            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3);
            push_uop(cpu, UOP_JSR_ABSL_ASM);
            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, UOP_BSR_PUSH);
            push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
            push_uop(cpu, UOP_WR_LO);
            push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
            push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family != FAM_JSR) continue;
                if (d->ea[0].kind != M68x::AM_absolute_long_data) continue;
                opcode_seq[opcode] = seq;
            }
        }
        for (auto k0 : jmodes) {
            u16 seq;
            const bool index = (k0 == M68x::AM_address_register_indirect_with_index
                             || k0 == M68x::AM_program_counter_with_index);
            if (k0 == M68x::AM_address_register_indirect) {
                seq = push_uop(cpu, UOP_JSR_AN_GO_RD);
            } else if constexpr (cpukind >= M68K_M68020) {
                if (index) {
                    // JSR: the return address must reflect any extra BD/outer-displacement words,
                    // not just the ext1 word.
                    seq = push_uop(cpu, UOP_EA_EXT1, 1, 0);
                    push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT);
                    push_uop(cpu, UOP_JMP_RESOLVE_EA);
                    push_uop(cpu, UOP_JSR_SNAPSHOT_RESULT);
                    push_uop(cpu, UOP_JMP_EA_TO_TARGET);
                    push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                    push_uop(cpu, UOP_JSR_JUMP1_RD);
                } else {
                    seq = push_uop(cpu, UOP_JSR_SETUP);
                    push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                    push_uop(cpu, UOP_WAIT_DYN);
                    push_uop(cpu, UOP_JSR_JUMP1_RD);
                }
            } else if constexpr (cpukind == M68K_M68010) {
                // 68010 also does the ext-word fall-through prefetch; only 68000 does not.
                seq = push_uop(cpu, UOP_JSR_SETUP);
                push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                push_uop(cpu, UOP_WAIT_DYN);
                push_uop(cpu, UOP_JSR_JUMP1_RD);
            } else {
                seq = push_uop(cpu, UOP_JSR_SETUP);
                push_uop(cpu, UOP_WAIT_DYN);
                push_uop(cpu, UOP_JSR_JUMP1_RD);
            }
            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, UOP_BSR_PUSH);
            push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
            push_uop(cpu, UOP_WR_LO);
            push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
            push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family != FAM_JSR) continue;
                if (d->ea[0].kind != k0) continue;
                opcode_seq[opcode] = seq;
            }
        }
    }

    {
        // JSR-to-odd-target: push the return address, then take the address error, so the group0
        // frame lands below the pushed return PC.
        cpu.SEQ_JSR_ODD_PUSH_FAULT = push_uop(cpu, UOP_BSR_PUSH);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
        push_uop(cpu, UOP_WR_LO);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
        push_uop(cpu, UOP_JSR_ODD_FAULT);

        // Redirect-to-odd: read the op+2 stream word, then take the address error.
        cpu.SEQ_REDIRECT_ODD_REFILL = push_uop(cpu, UOP_REDIRECT_REFILL_SETUP);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_CHK_REFILL_END);
        push_uop(cpu, UOP_REDIRECT_FAULT);
    }

    {
        struct MM { M68x::ins_family fn; u8 dir; };
        static const MM mms[] = {
            {FAM_MOVEM_TO_MEM, 0},
            {FAM_MOVEM_TO_REG, 1},
        };
        auto emit_movem_body = [&](u8 dir, u8 sz, bool an_base, bool defer_shift = false) {
            const u8 looplen = (sz == 2) ? 4 : 8;
            const uop_op T1 = (dir == 0) ? UOP_WR1 : UOP_RD1;
            const uop_op T2 = (dir == 0) ? UOP_WR2 : UOP_RD2;
            const uop_op T3 = (dir == 0) ? UOP_WR3 : UOP_RD3;
            // TO_REG+an_base: real hardware doesn't perform the trailing dummy-read.
            const bool an_base_reg_movem = (dir == 1 && an_base && cpukind >= M68K_M68010);
            // TO_REG: a dummy read after the last register transfer is genuine 68000 hardware behavior.
            const bool skip_dummy_68010plus = (dir == 1 && !an_base && cpukind >= M68K_M68010);
            const u8 step_ub = an_base_reg_movem ? 1 : (skip_dummy_68010plus ? 2 : 0);
            push_uop(cpu, UOP_MOVEM_STEP, dir, step_ub, looplen - 1);
            push_uop(cpu, T1); push_uop(cpu, T2);
            if (sz == 4) { push_uop(cpu, T3); push_uop(cpu, UOP_MOVEM_WORD2, dir); push_uop(cpu, T1); push_uop(cpu, T2); }
            push_uop(cpu, UOP_MOVEM_T3_AFTER, dir, looplen);
            if (dir == 1) { push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3); push_uop(cpu, UOP_MOVEM_WRITEBACK); }
            if (an_base_reg_movem) {
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
            } else if (defer_shift) {
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
            } else {
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
            }
        };
        static const M68x::address_modes emodes[] = {
            M68x::AM_address_register_indirect,
            M68x::AM_address_register_indirect_with_postincrement,
            M68x::AM_address_register_indirect_with_predecrement,
            M68x::AM_address_register_indirect_with_displacement,
            M68x::AM_absolute_short_data,
            M68x::AM_address_register_indirect_with_index,
            M68x::AM_program_counter_with_displacement,
            M68x::AM_program_counter_with_index,
            M68x::AM_absolute_long_data,
        };
        for (auto &mm : mms) {
            for (u8 sz = 2; sz <= 4; sz += 2) {
                for (auto k0 : emodes) {
                    const bool an_base = (k0 == M68x::AM_address_register_indirect ||
                                          k0 == M68x::AM_address_register_indirect_with_postincrement ||
                                          k0 == M68x::AM_address_register_indirect_with_predecrement);
                    const bool an_base_reg_movem = (mm.dir == 1 && an_base && cpukind >= M68K_M68010);
                    u16 seq = push_uop(cpu, UOP_PF0, an_base_reg_movem ? 1 : 0);
                    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2);
                    push_uop(cpu, UOP_PF3_MOVEM, an_base ? 1 : 0);
                    bool defer_shift = false;
                    if (an_base) {
                    } else if (k0 == M68x::AM_absolute_long_data) {
                        push_uop(cpu, UOP_EA_ABSL, 0, 0);
                        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3);
                        push_uop(cpu, UOP_EA_ABSL_LO);
                        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_ABSL_END);
                    } else {
                        const bool index = (k0 == M68x::AM_address_register_indirect_with_index
                                         || k0 == M68x::AM_program_counter_with_index);
                        defer_shift = (mm.dir == 1 && cpukind >= M68K_M68010 && !index
                                    && k0 == M68x::AM_address_register_indirect_with_displacement);
                        push_uop(cpu, UOP_EA_EXT1, 0, 0);
                        if (index) { push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT); }
                        if (!defer_shift) {
                            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                        }
                        // Full-format EA doesn't exist below 68020.
                        if constexpr (cpukind >= M68K_M68020) {
                            if (index) push_uop(cpu, UOP_MOVEM_RESOLVE_EA);
                        }
                    }
                    emit_movem_body(mm.dir, sz, an_base, defer_shift);
                    for (u32 opcode = 0; opcode < 65536; opcode++) {
                        const M68x::ins_t *d = &decoded[opcode];
                        if (d->family != mm.fn) continue;
                        if (d->ea[0].kind != k0) continue;
                        if (d->sz != sz) continue;
                        opcode_seq[opcode] = seq;
                    }
                }
            }
        }
    }

    {
        u16 setup = push_uop(cpu, UOP_DBCC_SETUP, 0, 5, 10);
        push_uop(cpu, UOP_WAIT_DYN);
        push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_LOOP);
        push_uop(cpu, UOP_WAIT_DYN);
        push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_LOOP);
        push_uop(cpu, UOP_WAIT_DYN);
        push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_DBCC_FALL_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
        for (u32 opcode = 0; opcode < 65536; opcode++)
            if (decoded[opcode].family == FAM_DBCC) opcode_seq[opcode] = setup;
        // 010+ DBcc branch-taken reads the ext-word fall-through at PC before branching.
        if constexpr (cpukind >= M68K_M68010) {
            cpu.SEQ_DBCC_TAKEN = push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, UOP_DBCC_TAKEN_JMP); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
        }
    }

    {
        u16 seq = push_uop(cpu, UOP_BSR_START);
        push_uop(cpu, UOP_WAIT_DYN);
        push_uop(cpu, UOP_BSR_PUSH);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
        push_uop(cpu, UOP_WR_LO);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
        push_uop(cpu, UOP_BSR_JUMP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1, 1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
        for (u32 opcode = 0; opcode < 65536; opcode++)
            if (decoded[opcode].family == FAM_BSR) opcode_seq[opcode] = seq;
    }

}
