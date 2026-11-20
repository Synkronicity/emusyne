template<M68x_kinds cpukind>
void core<cpukind>::build_register_sequences()
{
    core<cpukind> &cpu = *this;
    {
        u16 seq = push_uop(cpu, UOP_LINK_SETUP);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_LINK_PUSH);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
        push_uop(cpu, UOP_WR_LO);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
        push_uop(cpu, UOP_PF0);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
        for (u32 opcode = 0; opcode < 65536; opcode++)
            if (decoded[opcode].family == FAM_LINK) opcode_seq[opcode] = seq;
    }

    {
        // 68020+ LINK.L: a 32-bit displacement, the 3-word instruction opcode+dispHI+dispLO.
        u16 seq = push_uop(cpu, UOP_FETCH_IMM_HI);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_FETCH_IMM_LO);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_LINKL_PUSH);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
        push_uop(cpu, UOP_WR_LO);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
        push_uop(cpu, UOP_PF0);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
        for (u32 opcode = 0; opcode < 65536; opcode++)
            if (decoded[opcode].family == FAM_LINKL) opcode_seq[opcode] = seq;
    }

    {
        // 68020+ CAS2: both ea1/ea2 are always read. Opcode has no mode/reg bits at all:
        // addressing is entirely via register fields packed into the 32-bit extension word.
        cpu.SEQ_CAS2_WRITE[0] = push_uop(cpu, UOP_CAS2_WR_SETUP, 0, 0);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
        push_uop(cpu, UOP_CAS2_WR_SETUP, 1, 0);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
        push_uop(cpu, UOP_PF0);
        push_pf_tail_no_write(cpu);

        cpu.SEQ_CAS2_WRITE[1] = push_uop(cpu, UOP_CAS2_WR_SETUP, 0, 0);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
        push_uop(cpu, UOP_CAS2_WR_SETUP, 0, 1);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
        push_uop(cpu, UOP_CAS2_WR_SETUP, 1, 0);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
        push_uop(cpu, UOP_CAS2_WR_SETUP, 1, 1);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
        push_uop(cpu, UOP_PF0);
        push_pf_tail_no_write(cpu);

        u16 seqw = push_uop(cpu, UOP_FETCH_IMM_HI);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_FETCH_IMM_LO);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_CAS2_STASH_EXT);
        push_uop(cpu, UOP_CAS2_RD_SETUP, 0);
        push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3, 2);
        push_uop(cpu, UOP_CAS2_RD1_DONE);
        push_uop(cpu, UOP_CAS2_RD_SETUP, 1);
        push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3, 2);
        push_uop(cpu, UOP_CAS2_FINISH);
        push_pf_tail_no_write(cpu);
        for (u32 opcode = 0; opcode < 65536; opcode++)
            if (decoded[opcode].family == FAM_CAS2 && decoded[opcode].sz == 2) opcode_seq[opcode] = seqw;

        u16 seql = push_uop(cpu, UOP_FETCH_IMM_HI);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_FETCH_IMM_LO);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_CAS2_STASH_EXT);
        push_uop(cpu, UOP_CAS2_RD_SETUP, 0);
        push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_HI);
        push_uop(cpu, UOP_RD_LO); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_LO);
        push_uop(cpu, UOP_CAS2_RD1_DONE);
        push_uop(cpu, UOP_CAS2_RD_SETUP, 1);
        push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_HI);
        push_uop(cpu, UOP_RD_LO); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_LO);
        push_uop(cpu, UOP_CAS2_FINISH);
        push_pf_tail_no_write(cpu);
        for (u32 opcode = 0; opcode < 65536; opcode++)
            if (decoded[opcode].family == FAM_CAS2 && decoded[opcode].sz == 4) opcode_seq[opcode] = seql;
    }

    {
        u16 seq = push_uop(cpu, UOP_UNLK_READ);
        push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_HI);
        push_uop(cpu, UOP_RD_LO); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_LO);
        push_uop(cpu, UOP_UNLK_WRITE);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
        for (u32 opcode = 0; opcode < 65536; opcode++)
            if (decoded[opcode].family == FAM_UNLK) opcode_seq[opcode] = seq;
    }

    {
        u16 seq = push_uop(cpu, UOP_FETCH_IMM);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_BITOP_M, 0, ASRC_DR);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3);
        push_uop(cpu, UOP_WAIT);
        push_uop(cpu, UOP_WAIT_DONE);
        for (u32 opcode = 0; opcode < 65536; opcode++) {
            const M68x::ins_t *d = &decoded[opcode];
            if (d->family != FAM_BTST_dr_ea) continue;
            if (d->ea[1].kind != M68x::AM_immediate) continue;
            opcode_seq[opcode] = seq;
        }
    }

    {
        struct BS { u8 op; M68x::ins_family fn; };
        static const BS bss[] = {
            {0, FAM_BTST_ea}, {1, FAM_BCHG_ea},
            {2, FAM_BCLR_ea}, {3, FAM_BSET_ea},
        };
        for (auto &b : bss) {
            u16 seq = push_uop(cpu, UOP_FETCH_BIT);
            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, UOP_BITOP_DI, b.op);
            push_pf_tail_no_write_dyn(cpu);
            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family != b.fn) continue;
                if (d->ea[0].kind != M68x::AM_data_register_direct) continue;
                opcode_seq[opcode] = seq;
            }
        }
    }

    {
        u16 seq = push_uop(cpu, UOP_MOVEQ);
        push_pf_tail_no_write(cpu);
        for (u32 opcode = 0; opcode < 65536; opcode++) {
            if (decoded[opcode].family == FAM_MOVEQ)
                opcode_seq[opcode] = seq;
        }
    }

    {
        u16 seq = push_uop(cpu, UOP_TST_DR);
        push_pf_tail_no_write(cpu);
        for (u32 opcode = 0; opcode < 65536; opcode++) {
            const M68x::ins_t *d = &decoded[opcode];
            if (d->family != FAM_TST) continue;
            if (d->operand_mode != M68x::OM_r) continue;
            if (d->ea[0].kind != M68x::AM_data_register_direct) continue;
            opcode_seq[opcode] = seq;
        }
        // 68020+ TST An, word/long only.
        if constexpr (cpukind >= M68K_M68020) {
            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family != FAM_TST) continue;
                if (d->ea[0].kind != M68x::AM_address_register_direct) continue;
                opcode_seq[opcode] = seq;
            }
        }
    }

    // 68020+ TST #imm
    if constexpr (cpukind >= M68K_M68020) {
        for (u8 sz = 1; sz <= 4; sz++) {
            if (sz == 3) continue;
            u16 seq;
            if (sz == 4) {
                seq = push_uop(cpu, UOP_FETCH_IMM_HI);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                push_uop(cpu, UOP_FETCH_IMM_LO);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            } else {
                seq = push_uop(cpu, UOP_FETCH_IMM);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            }
            push_uop(cpu, UOP_UNARY_M, UNA_TST);
            push_pf_tail_no_write(cpu);
            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family != FAM_TST) continue;
                if (d->ea[0].kind != M68x::AM_immediate) continue;
                if (d->sz != sz) continue;
                opcode_seq[opcode] = seq;
            }
        }
    }

    {
        u16 seq = push_uop(cpu, UOP_SWAP);
        push_pf_tail_no_write(cpu);
        for (u32 opcode = 0; opcode < 65536; opcode++)
            if (decoded[opcode].family == FAM_SWAP)
                opcode_seq[opcode] = seq;
    }

    {
        u16 seq = push_uop(cpu, UOP_EXT);
        push_pf_tail_no_write(cpu);
        for (u32 opcode = 0; opcode < 65536; opcode++) {
            const M68x::ins_t *d = &decoded[opcode];
            if (d->family != FAM_EXT) continue;
            if (d->ea[0].kind != M68x::AM_data_register_direct) continue;
            opcode_seq[opcode] = seq;
        }
    }

    {
        struct UEntry { uop_op op; M68x::ins_family fn; };
        static const UEntry us[] = {
            {UOP_CLR_DR, FAM_CLR},
            {UOP_NOT_DR, FAM_NOT},
            {UOP_NEG_DR, FAM_NEG},
            {UOP_NEGX_DR, FAM_NEGX},
        };
        for (auto &u : us) {
            u16 bw = push_uop(cpu, u.op); push_pf_tail_no_write(cpu);
            u16 lw = push_uop(cpu, u.op); push_pf_tail_no_write_waits(cpu, 2);
            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family != u.fn) continue;
                if (d->operand_mode != M68x::OM_r) continue;
                if (d->ea[0].kind != M68x::AM_data_register_direct) continue;
                opcode_seq[opcode] = (d->sz == 4) ? lw : bw;
            }
        }
    }

    {
        u16 seq = push_uop(cpu, UOP_SCC_DR);
        push_pf_tail_write_dr_dyn(cpu);
        for (u32 opcode = 0; opcode < 65536; opcode++) {
            const M68x::ins_t *d = &decoded[opcode];
            if (d->family != FAM_SCC) continue;
            if (d->ea[1].kind != M68x::AM_data_register_direct) continue;
            opcode_seq[opcode] = seq;
        }
    }

    {
        static const M68x::address_modes alterable[] = {
            M68x::AM_address_register_indirect,
            M68x::AM_address_register_indirect_with_postincrement,
            M68x::AM_address_register_indirect_with_predecrement,
            M68x::AM_address_register_indirect_with_displacement,
            M68x::AM_absolute_short_data,
            M68x::AM_address_register_indirect_with_index,
            M68x::AM_absolute_long_data,
        };
        for (auto k1 : alterable) {
            u16 seq = emit_ea_read(cpu, k1, 1, 1);
            push_uop(cpu, UOP_SCC_M);
            push_rmw_tail(cpu, 1);
            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family != FAM_SCC) continue;
                if (d->ea[1].kind != k1) continue;
                opcode_seq[opcode] = seq;
            }
        }
    }

    {
        struct AEntry { uop_op op; M68x::ins_family fn; bool is_cmpa; };
        static const AEntry as[] = {
            {UOP_ADDA_RA, FAM_ADDA, false},
            {UOP_SUBA_RA, FAM_SUBA, false},
            {UOP_CMPA_RA, FAM_CMPA, true},
        };
        static const M68x::address_modes srcmodes[] = {
            M68x::AM_data_register_direct, M68x::AM_address_register_direct, M68x::AM_immediate,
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
        for (auto &a : as) {
            for (auto k0 : srcmodes) {
                for (u8 sz = 2; sz <= 4; sz += 2) {
                    const bool reg = (k0 == M68x::AM_data_register_direct || k0 == M68x::AM_address_register_direct);
                    const bool imm = (k0 == M68x::AM_immediate);
                    const u32 waits = a.is_cmpa ? 2u : ((sz == 4 && !reg && !imm) ? 2u : 4u);
                    u16 seq;
                    if (reg) {
                        seq = push_uop(cpu, a.op, 0, ASRC_DR);
                    } else if (imm) {
                        if (sz == 4) {
                            seq = push_uop(cpu, UOP_FETCH_IMM_HI);
                            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                            push_uop(cpu, UOP_FETCH_IMM_LO);
                            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                        } else {
                            seq = push_uop(cpu, UOP_FETCH_IMM);
                            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                        }
                        push_uop(cpu, a.op, 0, ASRC_MEM);
                    } else {
                        seq = emit_ea_read(cpu, k0, sz, 0);
                        push_uop(cpu, a.op, 0, ASRC_MEM);
                    }
                    push_pf_tail_no_write_waits(cpu, waits);
                    for (u32 opcode = 0; opcode < 65536; opcode++) {
                        const M68x::ins_t *d = &decoded[opcode];
                        if (d->family != a.fn) continue;
                        if (d->ea[1].kind != M68x::AM_address_register_direct) continue;
                        if (d->ea[0].kind != k0) continue;
                        if (d->sz != sz) continue;
                        opcode_seq[opcode] = seq;
                    }
                }
            }
        }
    }

    {
        struct SEntry { uop_op op; M68x::ins_family qimm; M68x::ins_family dr; };
        static const SEntry ss[] = {
            {UOP_ASL_DR, FAM_ASL_qimm_dr, FAM_ASL_dr_dr},
            {UOP_ASR_DR, FAM_ASR_qimm_dr, FAM_ASR_dr_dr},
            {UOP_LSL_DR, FAM_LSL_qimm_dr, FAM_LSL_dr_dr},
            {UOP_LSR_DR, FAM_LSR_qimm_dr, FAM_LSR_dr_dr},
            {UOP_ROL_DR, FAM_ROL_qimm_dr, FAM_ROL_dr_dr},
            {UOP_ROR_DR, FAM_ROR_qimm_dr, FAM_ROR_dr_dr},
            {UOP_ROXL_DR, FAM_ROXL_qimm_dr, FAM_ROXL_dr_dr},
            {UOP_ROXR_DR, FAM_ROXR_qimm_dr, FAM_ROXR_dr_dr},
        };
        for (auto &s : ss) {
            u16 seq = push_uop(cpu, s.op);
            push_pf_tail_write_dr_dyn(cpu);
            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family == s.qimm || d->family == s.dr)
                    opcode_seq[opcode] = seq;
            }
        }
    }

    {
        struct ME { u8 sgn; M68x::ins_family fn; };
        static const ME ms[] = {
            {0, FAM_MULU},
            {1, FAM_MULS},
        };
        static const M68x::address_modes srcmodes[] = {
            M68x::AM_data_register_direct, M68x::AM_immediate,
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
        for (auto &m : ms) {
            for (auto k0 : srcmodes) {
                u16 seq;
                if (k0 == M68x::AM_data_register_direct) {
                    seq = push_uop(cpu, UOP_MUL, m.sgn, ASRC_DR);
                } else if (k0 == M68x::AM_immediate) {
                    seq = push_uop(cpu, UOP_FETCH_IMM);
                    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                    push_uop(cpu, UOP_MUL, m.sgn, ASRC_MEM);
                } else {
                    seq = emit_ea_read(cpu, k0, 2, 0);
                    push_uop(cpu, UOP_MUL, m.sgn, ASRC_MEM);
                }
                push_pf_tail_no_write_dyn(cpu);
                for (u32 opcode = 0; opcode < 65536; opcode++) {
                    const M68x::ins_t *d = &decoded[opcode];
                    if (d->family != m.fn) continue;
                    if (d->ea[1].kind != M68x::AM_data_register_direct) continue;
                    if (d->ea[0].kind != k0) continue;
                    opcode_seq[opcode] = seq;
                }
            }
        }
    }

    {
        struct DE { uop_op op; M68x::ins_family fn; };
        static const DE ds[] = {
            {UOP_DIVU, FAM_DIVU},
            {UOP_DIVS, FAM_DIVS},
        };
        static const M68x::address_modes srcmodes[] = {
            M68x::AM_data_register_direct, M68x::AM_immediate,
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
        for (auto &dd : ds) {
            for (auto k0 : srcmodes) {
                u16 seq;
                if (k0 == M68x::AM_data_register_direct) {
                    seq = push_uop(cpu, dd.op, 0, ASRC_DR);
                } else if (k0 == M68x::AM_immediate) {
                    seq = push_uop(cpu, UOP_FETCH_IMM);
                    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                    push_uop(cpu, dd.op, 0, ASRC_MEM);
                } else {
                    seq = emit_ea_read(cpu, k0, 2, 0);
                    push_uop(cpu, dd.op, 0, ASRC_MEM);
                }
                push_uop(cpu, UOP_WAIT_DYN);
                push_uop(cpu, UOP_DIV_WRITE);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
                for (u32 opcode = 0; opcode < 65536; opcode++) {
                    const M68x::ins_t *d = &decoded[opcode];
                    if (d->family != dd.fn) continue;
                    if (d->ea[1].kind != M68x::AM_data_register_direct) continue;
                    if (d->ea[0].kind != k0) continue;
                    opcode_seq[opcode] = seq;
                }
            }
        }
    }

    {
        struct SM { u8 type; M68x::ins_family fn; };
        static const SM sms[] = {
            {0, FAM_ASL_ea}, {1, FAM_ASR_ea},
            {2, FAM_LSL_ea}, {3, FAM_LSR_ea},
            {4, FAM_ROL_ea}, {5, FAM_ROR_ea},
            {6, FAM_ROXL_ea}, {7, FAM_ROXR_ea},
        };
        static const M68x::address_modes alterable[] = {
            M68x::AM_address_register_indirect,
            M68x::AM_address_register_indirect_with_postincrement,
            M68x::AM_address_register_indirect_with_predecrement,
            M68x::AM_address_register_indirect_with_displacement,
            M68x::AM_absolute_short_data,
            M68x::AM_address_register_indirect_with_index,
            M68x::AM_absolute_long_data,
        };
        for (auto &s : sms) {
            for (auto k0 : alterable) {
                u16 seq = emit_ea_read(cpu, k0, 2, 0);
                push_uop(cpu, UOP_SHIFT_M, s.type);
                push_rmw_tail(cpu, 2);
                for (u32 opcode = 0; opcode < 65536; opcode++) {
                    const M68x::ins_t *d = &decoded[opcode];
                    if (d->family != s.fn) continue;
                    if (d->ea[0].kind != k0) continue;
                    opcode_seq[opcode] = seq;
                }
            }
        }
    }

    {
        u16 seq = push_uop(cpu, UOP_EXG);
        push_pf_tail_no_write_waits(cpu, 2);
        for (u32 opcode = 0; opcode < 65536; opcode++)
            if (decoded[opcode].family == FAM_EXG)
                opcode_seq[opcode] = seq;
    }

    {
        struct BEntry { uop_op op; M68x::ins_family fn; };
        static const BEntry bs[] = {
            {UOP_ABCD_DR, FAM_ABCD},
            {UOP_SBCD_DR, FAM_SBCD},
        };
        for (auto &b : bs) {
            u16 seq = push_uop(cpu, b.op);
            push_pf_tail_write_dr_waits(cpu, 2);
            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family != b.fn) continue;
                if (d->operand_mode != M68x::OM_r_r) continue;
                if (d->ea[0].kind != M68x::AM_data_register_direct) continue;
                if (d->ea[1].kind != M68x::AM_data_register_direct) continue;
                opcode_seq[opcode] = seq;
            }
        }
    }

    {
        struct MX { u8 op; M68x::ins_family fn; bool only_byte; };
        static const MX mxs[] = {
            {0, FAM_ABCD, true},
            {1, FAM_SBCD, true},
            {2, FAM_ADDX, false},
            {3, FAM_SUBX, false},
        };
        for (auto &mx : mxs) {
            for (u8 sz = 1; sz <= 4; sz++) {
                if (sz == 3) continue;
                if (mx.only_byte && sz != 1) continue;
                u16 seq;
                if (sz == 4) {
                    seq = push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT);
                    push_uop(cpu, UOP_RD_EA_RL, 4, 0);
                    push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_RLO);
                    push_uop(cpu, UOP_RD_RHI); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_CMPM, 4);
                    push_uop(cpu, UOP_RD_EA_RL, 4, 1);
                    push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_RLO);
                    push_uop(cpu, UOP_RD_RHI); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_RHI);
                } else {
                    seq = push_read_ea(cpu, sz, true, 0);
                    stash_last_read_for_cmpm(cpu);
                    push_read_ea(cpu, sz, false, 1, 2);
                }
                push_uop(cpu, UOP_BCDX_M, mx.op);
                if (sz == 4) {
                    push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
                    push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                    push_uop(cpu, UOP_WR_RMW_HI); push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3_END);
                } else {
                    push_rmw_tail(cpu, sz);
                }
                for (u32 opcode = 0; opcode < 65536; opcode++) {
                    const M68x::ins_t *d = &decoded[opcode];
                    if (d->family != mx.fn) continue;
                    if (d->ea[0].kind != M68x::AM_address_register_indirect_with_predecrement) continue;
                    if (d->ea[1].kind != M68x::AM_address_register_indirect_with_predecrement) continue;
                    if (d->sz != sz) continue;
                    opcode_seq[opcode] = seq;
                }
            }
        }
    }

}
