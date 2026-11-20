template<M68x_kinds cpukind>
void core<cpukind>::build_extended_sequences()
{
    core<cpukind> &cpu = *this;
    {
        // 68010+ MOVEC. Privileged. 2-word instruction. Two opcodes, Rc->Rn read, Rn->Rc write;
        // register-select decode from the fetched extension word.
        u16 rd_seq = push_uop(cpu, UOP_MOVEC_FETCH_EXT);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_MOVEC_RC_TO_RN);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);

        u16 wr_seq = push_uop(cpu, UOP_MOVEC_FETCH_EXT);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_MOVEC_RN_TO_RC);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);

        for (u32 opcode = 0; opcode < 65536; opcode++) {
            const M68x::ins_t *d = &decoded[opcode];
            if (d->family != FAM_MOVEC) continue;
            opcode_seq[opcode] = (d->variant == 0) ? rd_seq : wr_seq;
            opcode_priv[opcode] = 1;
        }
    }

    {
        // 68010+ MOVES. Privileged. ONE opcode serves BOTH directions; the ext word's dr bit picks
        // the path. The memory access uses SFC/DFC.
        static const M68x::address_modes moves_modes[] = {
            M68x::AM_address_register_indirect,
            M68x::AM_address_register_indirect_with_postincrement,
            M68x::AM_address_register_indirect_with_predecrement,
            M68x::AM_address_register_indirect_with_displacement,
            M68x::AM_address_register_indirect_with_index,
            M68x::AM_absolute_short_data,
            M68x::AM_absolute_long_data,
        };
        for (u32 sz : {1u, 2u, 4u}) {
            for (auto k0 : moves_modes) {
                u16 seq = push_uop(cpu, UOP_MOVES_FETCH_EXT);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                u16 dispatch = push_uop(cpu, UOP_MOVES_DISPATCH);

                push_moves_read_path(cpu, k0, static_cast<u8>(sz));
                push_uop(cpu, UOP_MOVES_RD_DONE);
                push_pf_tail_no_write(cpu);

                const u16 write_start = static_cast<u16>(cpu.uop_pool_top);
                push_moves_write_path(cpu, k0, static_cast<u8>(sz));

                uop_pool[dispatch].b = static_cast<u8>(write_start - dispatch - 1);

                for (u32 opcode = 0; opcode < 65536; opcode++) {
                    const M68x::ins_t *d = &decoded[opcode];
                    if (d->family != FAM_MOVES) continue;
                    if (d->sz != sz) continue;
                    if (d->ea[0].kind != k0) continue;
                    opcode_seq[opcode] = seq;
                    opcode_priv[opcode] = 1;
                }
            }
        }
    }

    {
        // 68020+ TRAPcc: no/word/long operand; the operand must be consumed from the instruction
        // stream but is otherwise unused by the CPU itself.
        u16 seq0 = push_uop(cpu, UOP_PF0);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_TRAPCC_PF0);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_TRAPCC_PF3);

        u16 seq1 = push_uop(cpu, UOP_FETCH_IMM, 1);
        push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_TRAPCC_PF0);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_TRAPCC_PF3);

        u16 seq2 = push_uop(cpu, UOP_TRAPCC_PF0);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_TRAPCC_PF3);

        for (u32 opcode = 0; opcode < 65536; opcode++) {
            const M68x::ins_t *d = &decoded[opcode];
            if (d->family != FAM_TRAPCC) continue;
            opcode_seq[opcode] = (d->variant == 0) ? seq0 : (d->variant == 1) ? seq1 : seq2;
        }
    }

    {
        // 68020+ CMP2/CHK2. Extension word immediately follows the opcode; then any EA
        // extension words are consumed, then the two bounds are read from the resulting EA.
        static const M68x::address_modes chk2cmp2_modes[] = {
            M68x::AM_address_register_indirect,
            M68x::AM_address_register_indirect_with_displacement,
            M68x::AM_address_register_indirect_with_index,
            M68x::AM_absolute_short_data,
            M68x::AM_absolute_long_data,
            M68x::AM_program_counter_with_displacement,
            M68x::AM_program_counter_with_index,
        };
        for (u32 sz : {1u, 2u, 4u}) {
            for (auto k0 : chk2cmp2_modes) {
                const bool program_read = (k0 == M68x::AM_program_counter_with_displacement) ||
                                          (k0 == M68x::AM_program_counter_with_index);
                u16 seq = push_uop(cpu, UOP_CHK2CMP2_FETCH_EXT);
                push_chk2cmp2_addr_path(cpu, k0);
                push_uop(cpu, UOP_CHK2CMP2_RD_LOWER, static_cast<u8>(sz), program_read ? 1 : 0);
                push_chk2cmp2_read_tail(cpu, static_cast<u8>(sz), program_read);
                push_uop(cpu, UOP_CHK2CMP2_RD_UPPER, static_cast<u8>(sz), program_read ? 1 : 0);
                push_chk2cmp2_read_tail(cpu, static_cast<u8>(sz), program_read);
                push_uop(cpu, UOP_CHK2CMP2_DONE, static_cast<u8>(sz));
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                push_uop(cpu, UOP_PF0);
                push_pf_tail_no_write(cpu);

                for (u32 opcode = 0; opcode < 65536; opcode++) {
                    const M68x::ins_t *d = &decoded[opcode];
                    if (d->family != FAM_CHK2CMP2) continue;
                    if (d->sz != sz) continue;
                    if (d->ea[0].kind != k0) continue;
                    opcode_seq[opcode] = seq;
                }
            }
        }
    }

    if constexpr (cpukind == M68K_M68020) {
        u16 seq = push_uop(cpu, UOP_PF0);
        push_pf_tail_no_write(cpu);
        for (u32 opcode = 0; opcode < 65536; opcode++) {
            if (decoded[opcode].family == FAM_RTM) opcode_seq[opcode] = seq;
        }
    }

    if constexpr (cpukind == M68K_M68020) {
        static const M68x::address_modes callm_modes[] = {
            M68x::AM_address_register_indirect,
            M68x::AM_address_register_indirect_with_displacement,
            M68x::AM_absolute_short_data,
            M68x::AM_address_register_indirect_with_index,
            M68x::AM_absolute_long_data,
            M68x::AM_program_counter_with_displacement,
            M68x::AM_program_counter_with_index,
        };
        for (auto k0 : callm_modes) {
            u16 seq;
            // An-indirect has NO ea extension word; the argument-count word occupies the position
            // immediately after the opcode.
            if (k0 == M68x::AM_address_register_indirect) {
                seq = push_uop(cpu, UOP_CALLM_AN_ADDR);
                push_uop(cpu, UOP_PF0);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                push_uop(cpu, UOP_PF0);
                push_pf_tail_no_write(cpu);
                for (u32 opcode = 0; opcode < 65536; opcode++) {
                    const M68x::ins_t *d = &decoded[opcode];
                    if (d->family != FAM_CALLM) continue;
                    if (d->ea[0].kind != k0) continue;
                    opcode_seq[opcode] = seq;
                }
                continue;
            } else if (k0 == M68x::AM_absolute_long_data) {
                seq = push_uop(cpu, UOP_EA_ABSL, 0, 0);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3);
                push_uop(cpu, UOP_EA_ABSL_LO);
            } else {
                const bool index = (k0 == M68x::AM_address_register_indirect_with_index)
                                || (k0 == M68x::AM_program_counter_with_index);
                seq = push_uop(cpu, UOP_EA_EXT1, index ? 1 : 0, 0);
                if (index) {
                    push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT);
                    if constexpr (cpukind >= M68K_M68020) {
                        push_uop(cpu, UOP_JMP_RESOLVE_EA);
                    }
                }
            }
            push_uop(cpu, UOP_CALLM_SKIP_ARGCOUNT);
            push_uop(cpu, UOP_PF0);
            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, UOP_PF0);
            push_pf_tail_no_write(cpu);
            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family != FAM_CALLM) continue;
                if (d->ea[0].kind != k0) continue;
                opcode_seq[opcode] = seq;
            }
        }
    }

    {
        // 68020+ 32x32 MUL.L/DIV.L. Every source EA except An-direct. Ext word: Dl/Dh/signed/64-bit
        // selector.
        static const M68x::address_modes muldivl_modes[] = {
            M68x::AM_data_register_direct,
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
        for (auto k0 : muldivl_modes) {
            const bool is_dr = (k0 == M68x::AM_data_register_direct);
            const bool is_imm = (k0 == M68x::AM_immediate);
            u16 mseq = push_uop(cpu, UOP_MUL_L_EXT);
            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            if (is_imm) {
                push_uop(cpu, UOP_FETCH_IMM_HI);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                push_uop(cpu, UOP_FETCH_IMM_LO);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            } else if (!is_dr) { emit_ea_read(cpu, k0, 4, 0); }
            push_uop(cpu, UOP_MUL_L, 0, is_dr ? ASRC_DR : ASRC_MEM);
            push_pf_tail_no_write(cpu);

            u16 dseq = push_uop(cpu, UOP_DIV_L_EXT);
            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            if (is_imm) {
                push_uop(cpu, UOP_FETCH_IMM_HI);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                push_uop(cpu, UOP_FETCH_IMM_LO);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            } else if (!is_dr) { emit_ea_read(cpu, k0, 4, 0); }
            push_uop(cpu, UOP_DIV_L, 0, is_dr ? ASRC_DR : ASRC_MEM);
            push_pf_tail_no_write(cpu);

            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->ea[0].kind != k0) continue;
                if (d->family == FAM_MUL_L) opcode_seq[opcode] = mseq;
                else if (d->family == FAM_DIV_L) opcode_seq[opcode] = dseq;
            }
        }
    }

    {
        // 68020+ CAS.b/CAS.w/CAS.l -- v1 scope: address-register-indirect family EA only
        // ((An)/(An)+/-(An)), same precedent as MUL_L/DIV_L/MOVES. (d16,An)/(An,Xn)/abs.w/
        // abs.l need a second extension word (the EA's own, beyond CAS's Dc/Du selector)
        // whose fetch didn't reduce to a predictable bus transaction against real corpus
        // data -- documented gap, not implemented (see decodes_020.inc note + quadra
        // memory). Shape corpus-verified (see UOP_CAS_COMPARE note): EA read happens
        // BEFORE the ext-word's own prefetch refill (opposite order from MUL_L/MOVES), and
        // an explicit extra refill + PF0 (address resetup for the following no-write tail)
        // is needed to account for the consumed CAS ext word.
        static const M68x::address_modes cas_modes[] = {
            M68x::AM_address_register_indirect,
            M68x::AM_address_register_indirect_with_postincrement,
            M68x::AM_address_register_indirect_with_predecrement,
        };
        for (auto k0 : cas_modes) {
            for (u32 sz : {1u, 2u, 4u}) {
                u16 seq = push_uop(cpu, UOP_CAS_FETCH_EXT);
                emit_ea_read(cpu, k0, static_cast<u8>(sz), 0);
                u16 cmp = push_uop(cpu, UOP_CAS_COMPARE);
                push_rmw_tail(cpu, static_cast<u8>(sz), true, true);
                u16 skip_target = static_cast<u16>(cpu.uop_pool_top);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                push_uop(cpu, UOP_PF0);
                push_pf_tail_no_write(cpu);
                uop_pool[cmp].b = static_cast<u8>(skip_target - cmp - 1);

                for (u32 opcode = 0; opcode < 65536; opcode++) {
                    const M68x::ins_t *d = &decoded[opcode];
                    if (d->family != FAM_CAS) continue;
                    if (d->sz != sz) continue;
                    if (d->ea[0].kind != k0) continue;
                    opcode_seq[opcode] = seq;
                }
            }
        }

        static const M68x::address_modes cas_ext1_modes[] = {
            M68x::AM_address_register_indirect_with_displacement,
            M68x::AM_address_register_indirect_with_index,
            M68x::AM_absolute_short_data,
        };
        for (auto k0 : cas_ext1_modes) {
            for (u32 sz : {1u, 2u, 4u}) {
                u16 seq = push_uop(cpu, UOP_CAS_FETCH_EXT);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                push_uop(cpu, UOP_EA_EXT1, 1, 0);
                if (k0 == M68x::AM_address_register_indirect_with_index) {
                    push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT);
                }
                push_uop(cpu, UOP_RD_AT, static_cast<u8>(sz));
                push_chk2cmp2_read_tail(cpu, static_cast<u8>(sz), false);
                u16 cmp = push_uop(cpu, UOP_CAS_COMPARE);
                push_rmw_tail(cpu, static_cast<u8>(sz), true, true);
                u16 skip_target = static_cast<u16>(cpu.uop_pool_top);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                push_uop(cpu, UOP_PF0);
                push_pf_tail_no_write(cpu);
                uop_pool[cmp].b = static_cast<u8>(skip_target - cmp - 1);

                for (u32 opcode = 0; opcode < 65536; opcode++) {
                    const M68x::ins_t *d = &decoded[opcode];
                    if (d->family != FAM_CAS) continue;
                    if (d->sz != sz) continue;
                    if (d->ea[0].kind != k0) continue;
                    opcode_seq[opcode] = seq;
                }
            }
        }

        for (u32 sz : {1u, 2u, 4u}) {
            u16 seq = push_uop(cpu, UOP_CAS_FETCH_EXT);
            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, UOP_EA_ABSL, 0, 0);
            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3);
            push_uop(cpu, UOP_EA_ABSL_LO);
            push_uop(cpu, UOP_RD_AT, static_cast<u8>(sz));
            push_chk2cmp2_read_tail(cpu, static_cast<u8>(sz), false);
            u16 cmp = push_uop(cpu, UOP_CAS_COMPARE);
            push_rmw_tail(cpu, static_cast<u8>(sz), true, true);
            u16 skip_target = static_cast<u16>(cpu.uop_pool_top);
            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, UOP_PF0);
            push_pf_tail_no_write(cpu);
            uop_pool[cmp].b = static_cast<u8>(skip_target - cmp - 1);

            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family != FAM_CAS) continue;
                if (d->sz != sz) continue;
                if (d->ea[0].kind != M68x::AM_absolute_long_data) continue;
                opcode_seq[opcode] = seq;
            }
        }
    }

    {
        // 68020+ PACK/UNPK register form, Dx,Dy,#adj.
        u16 pack_seq = push_uop(cpu, UOP_PACK_FETCH_EXT);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_PACK_REG_COMPUTE);
        push_pf_tail_write_dr(cpu);

        u16 unpk_seq = push_uop(cpu, UOP_PACK_FETCH_EXT);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_UNPK_REG_COMPUTE);
        push_pf_tail_write_dr(cpu);

        for (u32 opcode = 0; opcode < 65536; opcode++) {
            const M68x::ins_t *d = &decoded[opcode];
            if (d->family == FAM_PACK && d->operand_mode == M68x::OM_r_r) opcode_seq[opcode] = pack_seq;
            else if (d->family == FAM_UNPK && d->operand_mode == M68x::OM_r_r) opcode_seq[opcode] = unpk_seq;
        }
    }

    {
        // 68020+ PACK/UNPK memory form, -(Ax),-(Ay): every access is byte-sized, even the
        // "word-like" side, and each byte access predecrements its own address register
        // independently, by 2 instead of 1 if that register is A7. Byte accesses never fault
        // regardless of alignment.
        u16 pack_m_seq = push_uop(cpu, UOP_PACK_M_RD_HI);
        push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_PACK_M_RD_LO);
        push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_PACK_M_WRITE);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
        push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_PF0); push_pf_tail_no_write(cpu);

        u16 unpk_m_seq = push_uop(cpu, UOP_UNPK_M_RD);
        push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2);
        push_uop(cpu, UOP_UNPK_M_WRITE_HI);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
        push_uop(cpu, UOP_UNPK_M_WRITE_LO);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
        push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_PF0); push_pf_tail_no_write(cpu);

        for (u32 opcode = 0; opcode < 65536; opcode++) {
            const M68x::ins_t *d = &decoded[opcode];
            if (d->family == FAM_PACK && d->operand_mode == M68x::OM_ea_ea) opcode_seq[opcode] = pack_m_seq;
            else if (d->family == FAM_UNPK && d->operand_mode == M68x::OM_ea_ea) opcode_seq[opcode] = unpk_m_seq;
        }
    }

    {
        // 68020+ EXTB.L.
        u16 seq = push_uop(cpu, UOP_EXTB_L);
        push_pf_tail_no_write(cpu);
        for (u32 opcode = 0; opcode < 65536; opcode++)
            if (decoded[opcode].family == FAM_EXTB_L) opcode_seq[opcode] = seq;
    }

    {
        // 68020+ bitfield ops, Dn-direct EA.
        u16 seq = push_uop(cpu, UOP_BITFIELD_FETCH_EXT);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_BITFIELD_DN);
        push_pf_tail_no_write(cpu);
        for (u32 opcode = 0; opcode < 65536; opcode++)
            if (decoded[opcode].family == FAM_BITFIELD && decoded[opcode].ea[0].kind == M68x::AM_data_register_direct)
                opcode_seq[opcode] = seq;
    }

    {
        // 68020+ bitfield ops, memory EA.
        build_bitfield_mem_seqs(cpu);
        static const M68x::address_modes bitfield_mem_modes[] = {
            M68x::AM_address_register_indirect,
            M68x::AM_address_register_indirect_with_displacement,
            M68x::AM_address_register_indirect_with_index,
            M68x::AM_absolute_short_data,
            M68x::AM_absolute_long_data,
            M68x::AM_program_counter_with_displacement, // read-only variants only
            M68x::AM_program_counter_with_index, // read-only variants only
        };
        for (u32 variant = 0; variant < 8; variant++) {
            const bool read_only = (variant == 0 || variant == 1 || variant == 3 || variant == 5);
            const u32 num_modes = read_only ? 7u : 5u;
            for (u32 mi = 0; mi < num_modes; mi++) {
                const auto k0 = bitfield_mem_modes[mi];
                u16 seq = push_uop(cpu, UOP_BITFIELD_FETCH_EXT);
                push_chk2cmp2_addr_path(cpu, k0);
                push_uop(cpu, UOP_BITFIELD_MEM_PATCH);
                for (u32 opcode = 0; opcode < 65536; opcode++) {
                    const M68x::ins_t *d = &decoded[opcode];
                    if (d->family != FAM_BITFIELD) continue;
                    if (d->variant != variant) continue;
                    if (d->ea[0].kind != k0) continue;
                    opcode_seq[opcode] = seq;
                }
            }
        }
    }

}
