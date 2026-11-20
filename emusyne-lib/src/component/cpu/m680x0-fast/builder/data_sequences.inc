template<M68x_kinds cpukind>
void core<cpukind>::build_data_sequences()
{
    core<cpukind> &cpu = *this;
    {
        u16 seq = push_uop(cpu, UOP_PF0);
        push_pf_tail_no_write(cpu);
        opcode_seq[0x4E71] = seq;
    }

    {
        struct Kind { M68x::ins_family fn; bool is_move; alu_op op; bool write_back; };
        static const Kind kinds[] = {
            {FAM_ADD, false, AOP_ADD, true},
            {FAM_SUB, false, AOP_SUB, true},
            {FAM_AND, false, AOP_AND, true},
            {FAM_OR, false, AOP_OR, true},
            {FAM_EOR, false, AOP_EOR, true},
            {FAM_CMP, false, AOP_CMP, false},
            {FAM_MOVE, true, AOP_ADD, true},
        };
        std::map<u32, u16> memo;
        for (u32 opcode = 0; opcode < 65536; opcode++) {
            const M68x::ins_t *d = &decoded[opcode];
            const Kind *k = nullptr;
            for (auto &kk : kinds) if (d->family == kk.fn) { k = &kk; break; }
            if (k == nullptr) continue;
            const u32 key = static_cast<u32>(k->is_move)
                          | (static_cast<u32>(k->op) << 1)
                          | (static_cast<u32>(d->operand_mode) << 4)
                          | (static_cast<u32>(d->ea[0].kind) << 8)
                          | (static_cast<u32>(d->ea[1].kind) << 15)
                          | (static_cast<u32>(d->sz) << 22);
            auto it = memo.find(key);
            u16 seq;
            if (it != memo.end()) seq = it->second;
            else {
                seq = compile_ea_insn(cpu, k->is_move, k->op, k->write_back, d->operand_mode,
                                      d->ea[0].kind, d->ea[1].kind, d->sz);
                memo.emplace(key, seq);
            }
            if (seq != NO_SEQ) opcode_seq[opcode] = seq;
        }
    }

    {
        struct QEntry { alu_op op; M68x::ins_family fn; };
        static const QEntry qs[] = {
            {AOP_ADD, FAM_ADDQ},
            {AOP_SUB, FAM_SUBQ},
        };
        for (auto &q : qs) {
            u16 bw = push_uop(cpu, UOP_ALU, q.op, ASRC_QIMM); push_pf_tail_write_dr(cpu);
            u16 lw = push_uop(cpu, UOP_ALU, q.op, ASRC_QIMM); push_pf_tail_write_dr_waits(cpu, 4);
            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family != q.fn) continue;
                if (d->operand_mode != M68x::OM_qimm_r) continue;
                if (d->ea[1].kind != M68x::AM_data_register_direct) continue;
                opcode_seq[opcode] = (d->sz == 4) ? lw : bw;
            }
        }
    }

    {
        struct QAR { u8 sub; M68x::ins_family fn; };
        static const QAR qars[] = {
            {0, FAM_ADDQ_ar},
            {1, FAM_SUBQ_ar},
        };
        for (auto &q : qars) {
            u16 seq = push_uop(cpu, UOP_ADDQ_AR, q.sub);
            push_pf_tail_no_write_waits(cpu, 4);
            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family != q.fn) continue;
                if (d->ea[1].kind != M68x::AM_address_register_direct) continue;
                opcode_seq[opcode] = seq;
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
        struct QM { alu_op op; M68x::ins_family fn; };
        static const QM qms[] = {
            {AOP_ADD, FAM_ADDQ},
            {AOP_SUB, FAM_SUBQ},
        };
        for (auto &q : qms) {
            for (auto k1 : alterable) {
                for (u8 sz = 1; sz <= 4; sz++) {
                    if (sz == 3) continue;
                    u16 seq = emit_ea_read(cpu, k1, sz, 1);
                    push_uop(cpu, UOP_ALUI_M, q.op, ASRC_QIMM);
                    push_rmw_tail(cpu, sz);
                    for (u32 opcode = 0; opcode < 65536; opcode++) {
                        const M68x::ins_t *d = &decoded[opcode];
                        if (d->family != q.fn) continue;
                        if (d->ea[1].kind != k1) continue;
                        if (d->sz != sz) continue;
                        opcode_seq[opcode] = seq;
                    }
                }
            }
        }
    }

    {
        struct XEntry { alu_op op; M68x::ins_family fn; };
        static const XEntry xs[] = {
            {AOP_ADDX, FAM_ADDX},
            {AOP_SUBX, FAM_SUBX},
        };
        for (auto &x : xs) {
            u16 bw = push_uop(cpu, UOP_ALU, x.op, ASRC_DR); push_pf_tail_write_dr(cpu);
            u16 lw = push_uop(cpu, UOP_ALU, x.op, ASRC_DR); push_pf_tail_write_dr_waits(cpu, 4);
            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family != x.fn) continue;
                if (d->operand_mode != M68x::OM_r_r) continue;
                if (d->ea[0].kind != M68x::AM_data_register_direct) continue;
                if (d->ea[1].kind != M68x::AM_data_register_direct) continue;
                opcode_seq[opcode] = (d->sz == 4) ? lw : bw;
            }
        }
    }

    {
        struct IEntry { alu_op op; M68x::ins_family fn; };
        static const IEntry is[] = {
            {AOP_ADD, FAM_ADDI},
            {AOP_SUB, FAM_SUBI},
            {AOP_AND, FAM_ANDI},
            {AOP_OR, FAM_ORI},
            {AOP_EOR, FAM_EORI},
            {AOP_CMP, FAM_CMPI},
        };
        for (auto &ie : is) {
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
                push_uop(cpu, UOP_ALUI, ie.op);
                if (sz == 4) {
                    const u32 w = (ie.op == AOP_CMP) ? 2u : 4u;
                    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3);
                    for (u32 i = 1; i < w; i++) push_uop(cpu, UOP_WAIT);
                    push_uop(cpu, UOP_WAIT_DONE);
                } else {
                    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
                }
                for (u32 opcode = 0; opcode < 65536; opcode++) {
                    const M68x::ins_t *d = &decoded[opcode];
                    if (d->family != ie.fn) continue;
                    if (d->operand_mode != M68x::OM_r) continue;
                    if (d->ea[0].kind != M68x::AM_data_register_direct) continue;
                    if (d->sz != sz) continue;
                    opcode_seq[opcode] = seq;
                }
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
        static const M68x::address_modes cmpi_extra[] = {
            M68x::AM_program_counter_with_displacement,
            M68x::AM_program_counter_with_index,
        };
        struct IM { alu_op op; M68x::ins_family fn; bool write_back; };
        static const IM ims[] = {
            {AOP_ADD, FAM_ADDI, true},
            {AOP_SUB, FAM_SUBI, true},
            {AOP_AND, FAM_ANDI, true},
            {AOP_OR, FAM_ORI, true},
            {AOP_EOR, FAM_EORI, true},
            {AOP_CMP, FAM_CMPI, false},
        };
        for (auto &im : ims) {
            for (i32 mi = 0; mi < 9; mi++) {
                M68x::address_modes k;
                if (mi < 7) k = alterable[mi];
                else { if (im.write_back) continue; k = cmpi_extra[mi - 7]; }
                for (u8 sz = 1; sz <= 4; sz++) {
                    if (sz == 3) continue;
                    u16 seq;
                    if (sz == 4) {
                        seq = push_uop(cpu, UOP_FETCH_BIT_HI);
                        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                        push_uop(cpu, UOP_FETCH_BIT_LO);
                        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                    } else {
                        seq = push_uop(cpu, UOP_FETCH_BIT);
                        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                    }
                    emit_ea_read(cpu, k, sz, 0);
                    push_uop(cpu, UOP_ALUI_M, im.op);
                    if (im.write_back) {
                        push_rmw_tail(cpu, sz);
                    } else {
                        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
                    }
                    for (u32 opcode = 0; opcode < 65536; opcode++) {
                        const M68x::ins_t *d = &decoded[opcode];
                        if (d->family != im.fn) continue;
                        if (d->ea[0].kind != k) continue;
                        if (d->sz != sz) continue;
                        if (d->operand_mode == M68x::OM_r) continue;
                        opcode_seq[opcode] = seq;
                    }
                }
            }
        }
    }

    {
        static const M68x::address_modes umodes[] = {
            M68x::AM_address_register_indirect,
            M68x::AM_address_register_indirect_with_postincrement,
            M68x::AM_address_register_indirect_with_predecrement,
            M68x::AM_address_register_indirect_with_displacement,
            M68x::AM_absolute_short_data,
            M68x::AM_address_register_indirect_with_index,
            M68x::AM_absolute_long_data,
        };
        struct UEntry { unary_op op; M68x::ins_family fn; };
        static const UEntry us[] = {
            {UNA_CLR, FAM_CLR},
            {UNA_NEG, FAM_NEG},
            {UNA_NOT, FAM_NOT},
            {UNA_NEGX, FAM_NEGX},
        };
        for (auto &ue : us) {
            for (auto k0 : umodes) {
                for (u8 sz = 1; sz <= 4; sz++) {
                    if (sz == 3) continue;
                    u16 seq;
                    // CLR's dummy-read errata was fixed starting with 68010: write-only there.
                    if constexpr (cpukind >= M68K_M68010) {
                        if (ue.fn == FAM_CLR) {
                            seq = build_clr_write_only_seq(cpu, k0, sz);
                        } else {
                            seq = emit_ea_read(cpu, k0, sz, 0);
                            push_uop(cpu, UOP_UNARY_M, ue.op);
                            push_rmw_tail(cpu, sz);
                        }
                    } else {
                        seq = emit_ea_read(cpu, k0, sz, 0);
                        push_uop(cpu, UOP_UNARY_M, ue.op);
                        push_rmw_tail(cpu, sz);
                    }
                    for (u32 opcode = 0; opcode < 65536; opcode++) {
                        const M68x::ins_t *d = &decoded[opcode];
                        if (d->family != ue.fn) continue;
                        if (d->operand_mode != M68x::OM_ea) continue;
                        if (d->ea[0].kind != k0) continue;
                        if (d->sz != sz) continue;
                        opcode_seq[opcode] = seq;
                    }
                }
            }
        }
    }

    {
        static const M68x::address_modes tmodes[] = {
            M68x::AM_address_register_indirect,
            M68x::AM_address_register_indirect_with_postincrement,
            M68x::AM_address_register_indirect_with_predecrement,
            M68x::AM_address_register_indirect_with_displacement,
            M68x::AM_absolute_short_data,
            M68x::AM_address_register_indirect_with_index,
            M68x::AM_absolute_long_data,
        };
        static const M68x::address_modes tmodes_020[] = {
            M68x::AM_program_counter_with_displacement,
            M68x::AM_program_counter_with_index,
        };
        // 68020+ TST also reads (d16,PC)/(d8,PC,Xn) sources.
        if constexpr (cpukind >= M68K_M68020) for (auto k0 : tmodes_020) {
            for (u8 sz = 1; sz <= 4; sz++) {
                if (sz == 3) continue;
                u16 seq = emit_ea_read(cpu, k0, sz, 0);
                push_uop(cpu, UOP_UNARY_M, UNA_TST);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
                for (u32 opcode = 0; opcode < 65536; opcode++) {
                    const M68x::ins_t *d = &decoded[opcode];
                    if (d->family != FAM_TST) continue;
                    if (d->ea[0].kind != k0) continue;
                    if (d->sz != sz) continue;
                    opcode_seq[opcode] = seq;
                }
            }
        }
        for (auto k0 : tmodes) {
            for (u8 sz = 1; sz <= 4; sz++) {
                if (sz == 3) continue;
                u16 seq = emit_ea_read(cpu, k0, sz, 0);
                push_uop(cpu, UOP_UNARY_M, UNA_TST);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
                for (u32 opcode = 0; opcode < 65536; opcode++) {
                    const M68x::ins_t *d = &decoded[opcode];
                    if (d->family != FAM_TST) continue;
                    if (d->operand_mode != M68x::OM_ea) continue;
                    if (d->ea[0].kind != k0) continue;
                    if (d->sz != sz) continue;
                    opcode_seq[opcode] = seq;
                }
            }
        }
    }

    {
        static const M68x::address_modes msrc[] = {
            M68x::AM_data_register_direct,
            M68x::AM_address_register_direct,
            M68x::AM_immediate,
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
        for (u8 sz = 2; sz <= 4; sz += 2) {
            for (auto k0 : msrc) {
                u16 seq;
                if (k0 == M68x::AM_data_register_direct || k0 == M68x::AM_address_register_direct) {
                    seq = push_uop(cpu, UOP_MOVEA, 0, ASRC_DR); push_pf_tail_no_write(cpu);
                } else if (k0 == M68x::AM_immediate) {
                    if (sz == 4) {
                        seq = push_uop(cpu, UOP_FETCH_IMM_HI);
                        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                        push_uop(cpu, UOP_FETCH_IMM_LO);
                        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                    } else {
                        seq = push_uop(cpu, UOP_FETCH_IMM);
                        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                    }
                    push_uop(cpu, UOP_MOVEA, 0, ASRC_MEM); push_pf_tail_no_write(cpu);
                } else {
                    seq = emit_ea_read(cpu, k0, sz, 0);
                    push_uop(cpu, UOP_MOVEA, 0, ASRC_MEM); push_pf_tail_no_write(cpu);
                }
                for (u32 opcode = 0; opcode < 65536; opcode++) {
                    const M68x::ins_t *d = &decoded[opcode];
                    if (d->family != FAM_MOVEA) continue;
                    if (d->sz != sz) continue;
                    if (d->ea[1].kind != M68x::AM_address_register_direct) continue;
                    if (d->ea[0].kind != k0) continue;
                    opcode_seq[opcode] = seq;
                }
            }
        }
    }

    {
        static const M68x::address_modes lmodes[] = {
            M68x::AM_address_register_indirect,
            M68x::AM_address_register_indirect_with_displacement,
            M68x::AM_absolute_short_data,
            M68x::AM_program_counter_with_displacement,
            M68x::AM_absolute_long_data,
            M68x::AM_address_register_indirect_with_index,
            M68x::AM_program_counter_with_index,
        };
        for (auto k0 : lmodes) {
            u16 seq;
            if (k0 == M68x::AM_address_register_indirect) {
                seq = push_uop(cpu, UOP_LEA);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
            } else if (k0 == M68x::AM_absolute_long_data) {
                seq = push_uop(cpu, UOP_EA_ABSL, 0, 0);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3);
                push_uop(cpu, UOP_EA_ABSL_LO);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_ABSL_END);
                push_uop(cpu, UOP_LEA);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
            } else {
                const bool index = (k0 == M68x::AM_address_register_indirect_with_index
                                 || k0 == M68x::AM_program_counter_with_index);
                seq = push_uop(cpu, UOP_EA_EXT1, 0, 0);
                if (index) { push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT); }
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                if (index) { push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT); }
                push_uop(cpu, UOP_LEA);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
            }
            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family != FAM_LEA) continue;
                if (d->ea[1].kind != M68x::AM_address_register_direct) continue;
                if (d->ea[0].kind != k0) continue;
                opcode_seq[opcode] = seq;
            }
        }
    }

    {
        auto push_longword = [&](bool end_after = false) {
            push_uop(cpu, UOP_PEA_PUSH);
            push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
            push_uop(cpu, UOP_WR_LO);
            push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2);
            push_uop(cpu, end_after ? UOP_WR3_END : UOP_WR3);
        };
        static const M68x::address_modes pmodes[] = {
            M68x::AM_address_register_indirect,
            M68x::AM_address_register_indirect_with_displacement,
            M68x::AM_program_counter_with_displacement,
            M68x::AM_address_register_indirect_with_index,
            M68x::AM_program_counter_with_index,
            M68x::AM_absolute_short_data,
            M68x::AM_absolute_long_data,
        };
        for (auto k0 : pmodes) {
            u16 seq;
            if (k0 == M68x::AM_address_register_indirect) {
                seq = push_uop(cpu, UOP_PF0);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                push_longword(true);
            } else if (k0 == M68x::AM_absolute_long_data) {
                seq = push_uop(cpu, UOP_EA_ABSL, 0, 0);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3);
                push_uop(cpu, UOP_EA_ABSL_LO);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_ABSL_END);
                push_longword();
                push_uop(cpu, UOP_PF0);
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
            } else {
                const bool index = (k0 == M68x::AM_address_register_indirect_with_index
                                 || k0 == M68x::AM_program_counter_with_index);
                const bool absw = (k0 == M68x::AM_absolute_short_data);
                // Full format is a RUNTIME decision: the extension word's own bit8.
                const bool deferred = index && (cpukind >= M68K_M68020);
                seq = push_uop(cpu, UOP_EA_EXT1, deferred ? 1 : 0, 0);
                if (index) { push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT); }
                u16 pea_skip = 0;
                bool has_pea_skip = false;
                if constexpr (cpukind >= M68K_M68020) {
                    if (index) {
                        push_uop(cpu, UOP_JMP_RESOLVE_EA);
                        pea_skip = push_uop(cpu, UOP_PEA_SKIP_SHIFT_IF_FULL);
                        has_pea_skip = true;
                    }
                }
                push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                if (index) { push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT); }
                if (absw) {
                    push_longword();
                    push_uop(cpu, UOP_PF0);
                    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
                } else {
                    push_uop(cpu, UOP_PF0);
                    push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                    push_longword(true);
                    if (has_pea_skip) {
                        const u16 full_tail = push_uop(cpu, UOP_PF0);
                        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
                        push_longword();
                        // DATA-space write fc=1, program-space fc=2
                        push_uop(cpu, UOP_PF0);
                        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
                        uop_pool[pea_skip].b = static_cast<u8>(full_tail - pea_skip - 1);
                    }
                }
            }
            for (u32 opcode = 0; opcode < 65536; opcode++) {
                const M68x::ins_t *d = &decoded[opcode];
                if (d->family != FAM_PEA) continue;
                if (d->ea[0].kind != k0) continue;
                opcode_seq[opcode] = seq;
            }
        }
    }

}
