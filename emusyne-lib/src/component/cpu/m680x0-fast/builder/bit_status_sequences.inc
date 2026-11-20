template<M68x_kinds cpukind>
void core<cpukind>::build_bit_status_sequences()
{
    core<cpukind> &cpu = *this;
    {
        struct BOEntry { u8 op; M68x::ins_family fn; bool write_back; };
        static const BOEntry bos[] = {
            {0, FAM_BTST_dr_ea, false},
            {1, FAM_BCHG_dr_ea, true},
            {2, FAM_BCLR_dr_ea, true},
            {3, FAM_BSET_dr_ea, true},
        };
        for (auto &b : bos) {
            u16 drseq = push_uop(cpu, UOP_BITOP, b.op, ASRC_DR);
            if (b.write_back) push_pf_tail_write_dr_dyn(cpu); else push_pf_tail_no_write_dyn(cpu);
            u16 imseq = push_uop(cpu, UOP_FETCH_IMM);
            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, UOP_BITOP, b.op, ASRC_MEM);
            if (b.write_back) push_pf_tail_write_dr_dyn(cpu); else push_pf_tail_no_write_dyn(cpu);
            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family != b.fn) continue;
                if (d->ea[1].kind != M68x::AM_data_register_direct) continue;
                if (d->ea[0].kind == M68x::AM_data_register_direct) opcode_seq[opcode] = drseq;
                else if (d->ea[0].kind == M68x::AM_immediate) opcode_seq[opcode] = imseq;
            }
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
        static const M68x::address_modes btst_extra[] = {
            M68x::AM_program_counter_with_displacement,
            M68x::AM_program_counter_with_index,
        };
        struct BOM { u8 op; M68x::ins_family dr; M68x::ins_family im; bool write_back; };
        static const BOM boms[] = {
            {0, FAM_BTST_dr_ea, FAM_BTST_ea, false},
            {1, FAM_BCHG_dr_ea, FAM_BCHG_ea, true},
            {2, FAM_BCLR_dr_ea, FAM_BCLR_ea, true},
            {3, FAM_BSET_dr_ea, FAM_BSET_ea, true},
        };
        auto rmw_or_done = [&](bool wb) {
            if (wb) {
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                push_uop(cpu, UOP_WR_RMW, 1);
                push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3_END);
            } else {
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
            }
        };
        for (auto &b : boms) {
            for (i32 pass = 0; pass < 2; pass++) {
                for (i32 mi = 0; mi < 9; mi++) {
                    M68x::address_modes k;
                    if (mi < 7) k = alterable[mi];
                    else { if (b.write_back) continue; k = btst_extra[mi - 7]; }
                    u16 seq;
                    if (pass == 0) {
                        seq = emit_ea_read(cpu, k, 1, 1);
                        push_uop(cpu, UOP_BITOP_M, b.op, ASRC_DR);
                        rmw_or_done(b.write_back);
                    } else {
                        seq = push_uop(cpu, UOP_FETCH_BIT);
                        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                        emit_ea_read(cpu, k, 1, 0);
                        push_uop(cpu, UOP_BITOP_M, b.op, ASRC_MEM);
                        rmw_or_done(b.write_back);
                    }
                    M68x::ins_family fn = (pass == 0) ? b.dr : b.im;
                    const u8 opidx = (pass == 0) ? 1 : 0;
                    for (u32 opcode = 0; opcode < 65536; opcode++) {
                        const M68x::ins_t *d = &decoded[opcode];
                        if (d->family != fn) continue;
                        if (d->ea[opidx].kind != k) continue;
                        if (d->sz != 1) continue;
                        opcode_seq[opcode] = seq;
                    }
                }
            }
        }
    }

    {
        for (u8 sz = 1; sz <= 4; sz++) {
            if (sz == 3) continue;
            u16 seq = push_read_ea(cpu, sz, false, 0, 2);
            stash_last_read_for_cmpm(cpu);
            push_read_ea(cpu, sz, false, 1, 2);
            push_uop(cpu, UOP_CMPM);
            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family != FAM_CMPM) continue;
                if (d->sz != sz) continue;
                if (d->ea[0].kind != M68x::AM_address_register_indirect_with_postincrement) continue;
                if (d->ea[1].kind != M68x::AM_address_register_indirect_with_postincrement) continue;
                opcode_seq[opcode] = seq;
            }
        }
    }

    {
        u16 drseq = push_uop(cpu, UOP_NBCD, 0, ASRC_DR);
        push_pf_tail_no_write_dyn(cpu);
        for (u32 opcode = 0; opcode < 65536; opcode++) {
            const M68x::ins_t *d = &decoded[opcode];
            if (d->family != FAM_NBCD) continue;
            if (d->ea[0].kind != M68x::AM_data_register_direct) continue;
            opcode_seq[opcode] = drseq;
        }
        static const M68x::address_modes alterable[] = {
            M68x::AM_address_register_indirect,
            M68x::AM_address_register_indirect_with_postincrement,
            M68x::AM_address_register_indirect_with_predecrement,
            M68x::AM_address_register_indirect_with_displacement,
            M68x::AM_absolute_short_data,
            M68x::AM_address_register_indirect_with_index,
            M68x::AM_absolute_long_data,
        };
        for (auto k0 : alterable) {
            u16 seq = emit_ea_read(cpu, k0, 1, 0);
            push_uop(cpu, UOP_NBCD, 0, ASRC_MEM);
            push_rmw_tail(cpu, 1);
            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family != FAM_NBCD) continue;
                if (d->ea[0].kind != k0) continue;
                opcode_seq[opcode] = seq;
            }
        }
    }

    {
        struct LI { M68x::ins_family fn; alu_op op; uop_op uop; bool priv; };
        static const LI lis[] = {
            {FAM_ANDI_TO_CCR, AOP_AND, UOP_LOGI_CCR, false},
            {FAM_ORI_TO_CCR, AOP_OR, UOP_LOGI_CCR, false},
            {FAM_EORI_TO_CCR, AOP_EOR, UOP_LOGI_CCR, false},
            {FAM_ANDI_TO_SR, AOP_AND, UOP_LOGI_SR, true},
            {FAM_ORI_TO_SR, AOP_OR, UOP_LOGI_SR, true},
            {FAM_EORI_TO_SR, AOP_EOR, UOP_LOGI_SR, true},
        };
        for (auto &li : lis) {
            u16 seq = push_uop(cpu, UOP_PF0);
            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, li.uop, li.op);
            push_branch_tail(cpu);
            for (u32 opcode = 0; opcode < 65536; opcode++)
                if (decoded[opcode].family == li.fn) { opcode_seq[opcode] = seq; opcode_priv[opcode] = li.priv; }
        }
    }

    {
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
        struct CR { M68x::ins_family fn; uop_op op; bool priv; };
        static const CR crs[] = {
            {FAM_MOVE_TO_CCR, UOP_TO_CCR, false},
            {FAM_MOVE_TO_SR, UOP_TO_SR, true},
        };
        for (auto &cr : crs) {
            for (auto k0 : srcmodes) {
                u16 seq = 0; bool first = true;
                auto emit = [&](uop_op o, u8 a, u8 b) { u16 idx = push_uop(cpu, o, a, b); if (first) { seq = idx; first = false; } };
                if (k0 == M68x::AM_data_register_direct) {
                    emit(cr.op, 0, ASRC_DR);
                } else if (k0 == M68x::AM_immediate) {
                    emit(UOP_FETCH_IMM, 0, 0);
                    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                    push_uop(cpu, cr.op, 0, ASRC_MEM);
                } else {
                    u16 idx = emit_ea_read(cpu, k0, 2, 0); if (first) { seq = idx; first = false; }
                    push_uop(cpu, cr.op, 0, ASRC_MEM);
                }
                push_branch_tail(cpu);
                for (u32 opcode = 0; opcode < 65536; opcode++) {
                    const M68x::ins_t *d = &decoded[opcode];
                    if (d->family != cr.fn) continue;
                    if (d->ea[0].kind != k0) continue;
                    opcode_seq[opcode] = seq;
                    opcode_priv[opcode] = cr.priv;
                }
            }
        }
    }

    {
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
        for (auto k0 : srcmodes) {
            for (u32 sz : {2u, 4u}) {
                const bool one_word_ext = k0 == M68x::AM_address_register_indirect_with_displacement ||
                                          k0 == M68x::AM_address_register_indirect_with_index ||
                                          k0 == M68x::AM_absolute_short_data ||
                                          k0 == M68x::AM_program_counter_with_displacement ||
                                          k0 == M68x::AM_program_counter_with_index;
                u16 seq;
                if (k0 == M68x::AM_data_register_direct) {
                    seq = push_uop(cpu, UOP_CHK, 0, ASRC_DR);
                } else if (k0 == M68x::AM_immediate) {
                    if constexpr (cpukind >= M68K_M68010) {
                        if (sz == 4) {
                            seq = push_uop(cpu, UOP_FETCH_IMM_HI, 1);
                            push_uop(cpu, UOP_FETCH_IMM_LO, 1);
                        } else {
                            seq = push_uop(cpu, UOP_FETCH_IMM, 1);
                        }
                    } else if (sz == 4) {
                        seq = push_uop(cpu, UOP_FETCH_IMM_HI);
                        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                        push_uop(cpu, UOP_FETCH_IMM_LO);
                        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                    } else {
                        seq = push_uop(cpu, UOP_FETCH_IMM);
                        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                    }
                    push_uop(cpu, UOP_CHK, 0, ASRC_MEM);
                } else if constexpr (cpukind >= M68K_M68010) {
                    if (one_word_ext) {
                    seq = push_chk_ext1_read(cpu, k0, static_cast<u8>(sz));
                    } else {
                        seq = emit_ea_read(cpu, k0, static_cast<u8>(sz), 0);
                        push_uop(cpu, UOP_CHK, 0, ASRC_MEM);
                    }
                } else {
                    seq = emit_ea_read(cpu, k0, static_cast<u8>(sz), 0);
                    push_uop(cpu, UOP_CHK, 0, ASRC_MEM);
                }
                if constexpr (cpukind >= M68K_M68010) {
                    if (one_word_ext)
                    push_uop(cpu, UOP_CHK, 0, ASRC_MEM);
                }
                push_uop(cpu, UOP_WAIT_DYN);
                if constexpr (cpukind >= M68K_M68010) {
                    if (one_word_ext && !(cpukind >= M68K_M68020 && sz == 4)) {
                        if constexpr (cpukind >= M68K_M68020) {
                            push_uop(cpu, UOP_CHK_REFILL_PF0);
                        } else {
                            push_uop(cpu, UOP_PF0);
                        }
                        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                    }
                }
                // 68010 doesn't support full-format EA at all.
                if (one_word_ext && sz == 4) {
                    if constexpr (cpukind >= M68K_M68020) {
                        push_uop(cpu, UOP_CHK_REFILL_PF0);
                    } else {
                        push_uop(cpu, UOP_PF0, 2);
                    }
                    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                }
                if constexpr (cpukind >= M68K_M68010) {
                    if (k0 == M68x::AM_immediate) {
                        const u32 extra = (sz == 4) ? 2u : 1u;
                        for (u32 i = 0; i < extra; i++) {
                            const u8 rewind = (i != 0) ? 0 : (sz == 4 ? 3 : 2);
                            push_uop(cpu, UOP_PF0, rewind); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                        }
                    }
                }
                push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
                for (u32 opcode = 0; opcode < 65536; opcode++) {
                    const M68x::ins_t *d = &decoded[opcode];
                    if (d->family != FAM_CHK) continue;
                    if (d->sz != sz) continue;
                    if (d->ea[1].kind != M68x::AM_data_register_direct) continue;
                    if (d->ea[0].kind != k0) continue;
                    opcode_seq[opcode] = seq;
                }
            }
        }
    }

    {
        for (u8 sz = 2; sz <= 4; sz += 2) {
            for (u8 dir = 0; dir < 2; dir++) {
                u16 seq = push_uop(cpu, UOP_MOVEP_EA, dir);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                for (u8 i = 0; i < sz; i++) {
                    if (dir == 0) {
                        push_uop(cpu, UOP_MOVEP_WR);
                        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
                    } else {
                        push_uop(cpu, UOP_MOVEP_RD);
                        push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_MOVEP);
                    }
                }
                push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
                for (u32 opcode = 0; opcode < 65536; opcode++) {
                    const M68x::ins_t *d = &decoded[opcode];
                    if (d->family != FAM_MOVEP) continue;
                    if (d->sz != sz) continue;
                    const bool is_write = (d->ea[0].kind == M68x::AM_data_register_direct);
                    if ((dir == 0) != is_write) continue;
                    opcode_seq[opcode] = seq;
                }
            }
        }
    }

    {
        u16 seq = push_uop(cpu, UOP_TRAP);
        for (u32 opcode = 0; opcode < 65536; opcode++)
            if (decoded[opcode].family == FAM_TRAP) opcode_seq[opcode] = seq;
    }

    {
        u16 seq = push_uop(cpu, UOP_TRAPV_PF0);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_TRAPV);
        for (u32 opcode = 0; opcode < 65536; opcode++)
            if (decoded[opcode].family == FAM_TRAPV) opcode_seq[opcode] = seq;
    }

    {
        u16 seq;
        if constexpr (cpukind >= M68K_M68010) {
            // 010+ STOP completes its prefetch pipeline before halting.
            seq = push_uop(cpu, UOP_PF0);
            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
            push_uop(cpu, UOP_STOP);
            push_uop(cpu, UOP_WAIT_DYN);
            push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2);
            push_uop(cpu, UOP_PF3_DONE_HALT);
        } else {
            seq = push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT);
            push_uop(cpu, UOP_WAIT);
            push_uop(cpu, UOP_STOP);
        }
        for (u32 opcode = 0; opcode < 65536; opcode++)
            if (decoded[opcode].family == FAM_STOP) { opcode_seq[opcode] = seq; opcode_priv[opcode] = 1; }
    }

    {
        u16 tas_seq[54];
        for (u16 &t : tas_seq) t = NO_SEQ;
        for (u32 opcode = 0; opcode < 65536; opcode++) {
            const M68x::ins_t *d = &decoded[opcode];
            if (d->family != FAM_TAS) continue;
            const M68x::address_modes k = d->ea[0].kind;
            if (tas_seq[k] == NO_SEQ) {
                if (k == M68x::AM_data_register_direct) {
                    tas_seq[k] = push_uop(cpu, UOP_TAS_DR);
                    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
                } else {
                    tas_seq[k] = emit_ea_read(cpu, k, 1, 0);
                    push_uop(cpu, UOP_TAS_M);
                    push_uop(cpu, UOP_WAIT_DYN);
                    push_uop(cpu, UOP_WR_RMW, 1);
                    push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
                    push_uop(cpu, UOP_PF0); push_pf_tail_no_write(cpu);
                }
            }
            opcode_seq[opcode] = tas_seq[k];
        }
    }

    {
        u16 seq = push_uop(cpu, UOP_RESET);
        push_uop(cpu, UOP_WAIT_DYN);
        push_uop(cpu, UOP_RESET_DONE);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
        for (u32 opcode = 0; opcode < 65536; opcode++)
            if (decoded[opcode].family == FAM_RESET) { opcode_seq[opcode] = seq; opcode_priv[opcode] = 1; }
    }

    {
        struct UE { M68x::ins_family fn; u8 dir; };
        static const UE ues[] = {
            {FAM_MOVE_TO_USP, 0},
            {FAM_MOVE_FROM_USP, 1},
        };
        for (auto &ue : ues) {
            u16 seq = push_uop(cpu, UOP_MOVE_USP, ue.dir);
            push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
            for (u32 opcode = 0; opcode < 65536; opcode++)
                if (decoded[opcode].family == ue.fn) { opcode_seq[opcode] = seq; opcode_priv[opcode] = 1; }
        }
    }

    {
        // MOVE FROM SR is unprivileged on 68000 but 68010+ made it privileged.
        constexpr bool from_sr_priv = (cpukind >= M68K_M68010);
        u16 drseq = push_uop(cpu, UOP_FROM_SR, 0, ASRC_DR);
        push_pf_tail_no_write_dyn(cpu);
        for (u32 opcode = 0; opcode < 65536; opcode++) {
            const M68x::ins_t *d = &decoded[opcode];
            if (d->family != FAM_MOVE_FROM_SR) continue;
            if (d->ea[0].kind != M68x::AM_data_register_direct) continue;
            opcode_seq[opcode] = drseq;
            opcode_priv[opcode] = from_sr_priv;
        }
        static const M68x::address_modes alterable[] = {
            M68x::AM_address_register_indirect,
            M68x::AM_address_register_indirect_with_postincrement,
            M68x::AM_address_register_indirect_with_predecrement,
            M68x::AM_address_register_indirect_with_displacement,
            M68x::AM_absolute_short_data,
            M68x::AM_address_register_indirect_with_index,
            M68x::AM_absolute_long_data,
        };
        for (auto k0 : alterable) {
            // MOVE FROM SR's memory destination is write-only on 68010+ hardware;
            // 68000 does read-then-write here.
            u16 seq;
            if constexpr (cpukind == M68K_M68000) {
                seq = emit_ea_read(cpu, k0, 2, 0);
                push_uop(cpu, UOP_FROM_SR, 0, ASRC_MEM);
                push_rmw_tail(cpu, 2);
            } else {
                seq = build_write_only_seq(cpu, k0, 2, UOP_FROM_SR, 0, ASRC_MEM);
            }
            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family != FAM_MOVE_FROM_SR) continue;
                if (d->ea[0].kind != k0) continue;
                opcode_seq[opcode] = seq;
                opcode_priv[opcode] = from_sr_priv;
            }
        }
    }

    {
        // 68010+ MOVE FROM CCR, never privileged.
        u16 drseq = push_uop(cpu, UOP_FROM_CCR, 0, ASRC_DR);
        push_pf_tail_no_write_dyn(cpu);
        for (u32 opcode = 0; opcode < 65536; opcode++) {
            const M68x::ins_t *d = &decoded[opcode];
            if (d->family != FAM_MOVE_FROM_CCR) continue;
            if (d->ea[0].kind != M68x::AM_data_register_direct) continue;
            opcode_seq[opcode] = drseq;
        }
        static const M68x::address_modes alterable_ccr[] = {
            M68x::AM_address_register_indirect,
            M68x::AM_address_register_indirect_with_postincrement,
            M68x::AM_address_register_indirect_with_predecrement,
            M68x::AM_address_register_indirect_with_displacement,
            M68x::AM_absolute_short_data,
            M68x::AM_address_register_indirect_with_index,
            M68x::AM_absolute_long_data,
        };
        for (auto k0 : alterable_ccr) {
            u16 seq = build_write_only_seq(cpu, k0, 2, UOP_FROM_CCR, 0, ASRC_MEM);
            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family != FAM_MOVE_FROM_CCR) continue;
                if (d->ea[0].kind != k0) continue;
                opcode_seq[opcode] = seq;
            }
        }
    }

}
