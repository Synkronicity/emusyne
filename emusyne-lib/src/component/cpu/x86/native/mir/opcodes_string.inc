
    // String ops: ESI/EDI advance by DF?-esz:esz. Source seg is DS or override, dest is ES.
    static void emit_string_norep(ectx &e, const cell_t &c, u32 op, bool force_slow = false) {
        constexpr u32 sk = SK_CACHED;
        const bool w = op & 1;
        const u32 bits = w ? (c.osize32 ? 32u : 16u) : 8u;
        const u32 esz = bits / 8;
        const u32 sseg = c.seg_override >= 0 ? static_cast<u32>(c.seg_override) : SEG_DS;
        switch (op) {
            case 0xAA: case 0xAB: // STOS: [ES:EDI] = acc
                load_reg_operand(e, 0, bits, e.ores);
                e.e2(c.asize32 ? MIR_MOV : MIR_UEXT16, e.r(e.tea), e.r(e.GR(7)));
                mem_write(e, SEG_ES, e.tea, esz, e.ores, sk, force_slow);
                break;
            case 0xAC: case 0xAD: // LODS: acc = [DS:ESI]
                e.e2(c.asize32 ? MIR_MOV : MIR_UEXT16, e.r(e.tea), e.r(e.GR(6)));
                mem_read(e, sseg, e.tea, esz, e.ores, sk, force_slow);
                if (bits == 32) sx32(e, e.ores);
                store_reg_operand(e, 0, bits, e.ores);
                break;
            case 0xA4: case 0xA5: // MOVS: [ES:EDI] = [DS:ESI]
                e.e2(c.asize32 ? MIR_MOV : MIR_UEXT16, e.r(e.tea), e.r(e.GR(6)));
                mem_read(e, sseg, e.tea, esz, e.ores, sk, force_slow);
                e.e2(c.asize32 ? MIR_MOV : MIR_UEXT16, e.r(e.tea), e.r(e.GR(7)));
                mem_write(e, SEG_ES, e.tea, esz, e.ores, sk, force_slow);
                break;
            case 0xA6: case 0xA7: // CMPS: acquire source before destination, as the Pentium does
                e.e2(c.asize32 ? MIR_MOV : MIR_UEXT16, e.r(e.tea), e.r(e.GR(6)));
                mem_read(e, sseg, e.tea, esz, e.oa, sk, force_slow);
                e.e2(c.asize32 ? MIR_MOV : MIR_UEXT16, e.r(e.tea), e.r(e.GR(7)));
                mem_read(e, SEG_ES, e.tea, esz, e.ob, sk, force_slow);
                e.alu(ALU_cmp, bits);
                break;
            default: // SCAS (AE/AF): cmp acc, [ES:EDI]
                load_reg_operand(e, 0, bits, e.oa);
                e.e2(c.asize32 ? MIR_MOV : MIR_UEXT16, e.r(e.tea), e.r(e.GR(7)));
                mem_read(e, SEG_ES, e.tea, esz, e.ob, sk, force_slow);
                e.alu(ALU_cmp, bits);
                break;
        }
        // ESI/EDI += DF ? -esz : esz
        e.ldf(e.L->f_df, e.t0);
        e.e3(MIR_MUL, e.r(e.t1), e.r(e.t0), e.i(2 * static_cast<i64>(esz)));
        e.e2(MIR_MOV, e.r(e.t2), e.i(esz));
        e.e3(MIR_SUB, e.r(e.t2), e.r(e.t2), e.r(e.t1));
        const MIR_reg_t delta = e.t2;
        const bool upd_si = (op == 0xA4 || op == 0xA5 || op == 0xA6 || op == 0xA7 ||
                             op == 0xAC || op == 0xAD);
        const bool upd_di = (op != 0xAC && op != 0xAD); // everything except LODS advances EDI
        if (upd_si) { e.e3(MIR_ADD, e.r(e.t3), e.r(e.GR(6)), e.r(delta)); if (c.asize32) e.set32(6, e.t3); else e.set16(6, e.t3); }
        if (upd_di) { e.e3(MIR_ADD, e.r(e.t3), e.r(e.GR(7)), e.r(delta)); if (c.asize32) e.set32(7, e.t3); else e.set16(7, e.t3); }
    }

    static bool rep_bulk_eligible(const ectx &e, const cell_t &c, u32 op) {
        if (!c.asize32 || (op != 0xA4 && op != 0xA5 && op != 0xAA && op != 0xAB)) return false;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        return false;
#else
        const u32 sseg = c.seg_override >= 0 ? static_cast<u32>(c.seg_override) : SEG_DS;
        if (!e.raw_write_active() || !(e.snap & (C::NSM_FLATW0 << SEG_ES))) return false;
        if ((op == 0xA4 || op == 0xA5) && (!e.raw_read_active() || !(e.snap & (C::NSM_FLAT0 << sseg)))) return false;
        return true;
#endif
    }

    static void emit_rep_bulk(ectx &e, const cell_t &c, u32 op, MIR_label_t Ltop, MIR_label_t Lstop) {
        const bool movs = op == 0xA4 || op == 0xA5;
        const u32 esz = (op & 1) ? (c.osize32 ? 4u : 2u) : 1u, lg = esz == 4 ? 2u : esz == 2 ? 1u : 0u;
        const auto reg = [&](const char *) { return e.temp(MIR_T_I64); };
        const auto n = reg("n"), t = reg("t"), bytes = reg("bytes"), src = reg("src"), dst = reg("dst"),
                   value = reg("value"), end = reg("end");
        e.ldf(e.L->f_df, e.t0);
        e.br(MIR_BNE, Ltop, e.r(e.t0), e.i(0));
        e.e2(MIR_UEXT32, e.r(n), e.r(e.GR(1)));
        e.br(MIR_UBLT, Ltop, e.r(n), e.i(4));
        e.e3(MIR_AND, e.r(t), e.r(e.GR(7)), e.i(0xFFF));
        e.br(MIR_BEQ, Ltop, e.r(t), e.i(0));
        e.e2(MIR_MOV, e.r(e.t0), e.i(0x1000));
        e.e3(MIR_SUB, e.r(t), e.r(e.t0), e.r(t));
        if (lg) e.e3(MIR_URSH, e.r(t), e.r(t), e.i(lg));
        MIR_label_t Lkeep = e.lab();
        e.br(MIR_UBGE, Lkeep, e.r(t), e.r(n));
        e.e2(MIR_MOV, e.r(n), e.r(t));
        e.place(Lkeep);
        if (movs) {
            e.e3(MIR_AND, e.r(t), e.r(e.GR(6)), e.i(0xFFF));
            e.br(MIR_BEQ, Ltop, e.r(t), e.i(0));
            e.e2(MIR_MOV, e.r(e.t0), e.i(0x1000));
            e.e3(MIR_SUB, e.r(t), e.r(e.t0), e.r(t));
            if (lg) e.e3(MIR_URSH, e.r(t), e.r(t), e.i(lg));
            MIR_label_t Lkeep2 = e.lab();
            e.br(MIR_UBGE, Lkeep2, e.r(t), e.r(n));
            e.e2(MIR_MOV, e.r(n), e.r(t));
            e.place(Lkeep2);
        }
        MIR_label_t Lkeep3 = e.lab();
        e.br(MIR_UBGE, Lkeep3, e.r(e.rep_left), e.r(n));
        e.e2(MIR_MOV, e.r(n), e.r(e.rep_left));
        e.place(Lkeep3);
        e.br(MIR_UBLT, Ltop, e.r(n), e.i(4));
        e.e3(MIR_LSH, e.r(bytes), e.r(n), e.i(lg));
        if (movs) {
            e.e3(MIR_SUBS, e.r(t), e.r(e.GR(7)), e.r(e.GR(6)));
            e.e2(MIR_UEXT32, e.r(t), e.r(t));
            e.br(MIR_UBLT, Ltop, e.r(t), e.r(bytes));
            e.e3(MIR_SUBS, e.r(t), e.r(e.GR(6)), e.r(e.GR(7)));
            e.e2(MIR_UEXT32, e.r(t), e.r(t));
            e.br(MIR_UBLT, Ltop, e.r(t), e.r(bytes));
            e.e2(MIR_UEXT32, e.r(src), e.r(e.GR(6)));
            if (!e.el1_direct_read) {
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_I64, e.L->hread, e.cpu));
                e.e3(MIR_ADD, e.r(src), e.r(src), e.r(e.t0));
            }
        } else {
            e.e2(esz == 4 ? MIR_UEXT32 : esz == 2 ? MIR_UEXT16 : MIR_UEXT8, e.r(value), e.r(e.GR(0)));
            e.e3(MIR_MUL, e.r(value), e.r(value),
                 e.i(esz == 4 ? 0x0000000100000001ll : esz == 2 ? 0x0001000100010001ll : 0x0101010101010101ll));
        }
        e.e2(MIR_UEXT32, e.r(dst), e.r(e.GR(7)));
        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_I64, e.L->hwrite, e.cpu));
        e.e3(MIR_ADD, e.r(dst), e.r(dst), e.r(e.t0));
        e.e3(MIR_ADD, e.r(end), e.r(dst), e.r(bytes));
        const auto move = [&](u32 size) {
            const MIR_type_t type = size == 8 ? MIR_T_I64 : size == 4 ? MIR_T_U32 : size == 2                                           ? MIR_T_U16 : MIR_T_U8;
            if (movs) {
                e.stage_raw_access();
                e.e2(MIR_MOV, e.r(value), e.m(type, 0, src));
                e.fault_anchor(false, value);
                e.finish_raw_access();
                e.e3(MIR_ADD, e.r(src), e.r(src), e.i(size));
            }
            e.stage_raw_access();
            e.e2(MIR_MOV, e.m(type, 0, dst), e.r(value));
            e.clear_staged_adj();
            e.e3(MIR_ADD, e.r(dst), e.r(dst), e.i(size));
        };
        MIR_label_t Lloop = e.lab(), Ltail = e.lab();
        e.place(Lloop);
        e.e3(MIR_SUB, e.r(t), e.r(end), e.r(dst));
        e.br(MIR_UBLT, Ltail, e.r(t), e.i(8));
        move(8);
        e.jmp(Lloop);
        e.place(Ltail);
        for (u32 size : {4u, 2u, 1u}) {
            if (size < esz) break;
            MIR_label_t Lnext = e.lab();
            e.e3(MIR_SUB, e.r(t), e.r(end), e.r(dst));
            e.br(MIR_UBLT, Lnext, e.r(t), e.i(size));
            move(size);
            e.place(Lnext);
        }
        const bool write_through = !e.st->fault_site_meta;
        e.e3(MIR_SUB, e.r(e.t0), e.r(e.GR(1)), e.r(n));
        e.set32(1, e.t0);
        if (write_through) e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->reg[1], e.cpu), e.r(e.GR(1)));
        if (movs) {
            e.e3(MIR_ADD, e.r(e.t0), e.r(e.GR(6)), e.r(bytes));
            e.set32(6, e.t0);
            if (write_through) e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->reg[6], e.cpu), e.r(e.GR(6)));
        }
        e.e3(MIR_ADD, e.r(e.t0), e.r(e.GR(7)), e.r(bytes));
        e.set32(7, e.t0);
        if (write_through) e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->reg[7], e.cpu), e.r(e.GR(7)));
        e.e3(MIR_SUB, e.r(e.rep_left), e.r(e.rep_left), e.r(n));
        if (e.st->dynamic_timing && e.st->fault_site_meta) e.rep_checkpoint();
        e.br(MIR_BEQ, Lstop, e.r(e.rep_left), e.i(0));
    }

    // A fault restarts with the pre-element count and pointers while retaining all previously
    // completed iterations.
    static void emit_string_rep(ectx &e, const cell_t &c, u32 op) {
        const bool is_cmp = (op == 0xA6 || op == 0xA7 || op == 0xAE || op == 0xAF);
        const bool repe = (c.rep == 0xF3); // REP/REPE; F2 = REPNE (only cmp ops read ZF)
        const bool upd_si = (op == 0xA4 || op == 0xA5 || op == 0xA6 || op == 0xA7 ||
                             op == 0xAC || op == 0xAD);
        const bool upd_di = (op != 0xAC && op != 0xAD);
        const i64 M = static_cast<i64>(e.prefix[e.k + 1] - e.prefix[e.k]);
        const i64 pk = static_cast<i64>(e.prefix[e.k]);

        if (!e.st->fault_site_meta) e.stage_fault();
        const bool rep_entry_staged_adj = e.stage_adj_pending;

#if defined(EMUSYNE_X64_PARA)
        if (is_cmp) e.fwritten |= 0x3f;
#endif
        e.pin(1);
        if (upd_si) e.pin(6); // ESI: MOVS/CMPS/LODS
        if (upd_di) e.pin(7); // EDI: MOVS/CMPS/STOS/SCAS
        if (op >= 0xAA && op <= 0xAF) e.pin(0); // accumulator: STOS/LODS/SCAS

        const auto rep_reg = [&](const char *) { return e.temp(MIR_T_I64); };
        e.rep_entry = rep_reg("entry");
        e.rep_left = rep_reg("left");
        e.rep_m = M;
        MIR_label_t Ltop = e.lab(), Lcomplete = e.lab(), Lyield = e.lab(),
                    Lyield_norw = e.lab(), Lcyc = e.lab(), Lstop = e.lab(), Lgo = e.lab();
        if (c.asize32) e.e2(MIR_UEXT32, e.r(e.rep_entry), e.r(e.GR(1)));
        else e.get16(1, e.rep_entry);
        e.br(MIR_BEQ, Lcomplete, e.r(e.rep_entry), e.i(0)); // zero count: complete
        e.e3(MIR_ADD, e.r(e.tcnt), e.r(e.gbudget), e.i(pk));
        e.e2(MIR_MOV, e.r(e.rep_left), e.r(e.rep_entry));
        if (M) {
            e.e3(MIR_MUL, e.r(e.t0), e.r(e.rep_entry), e.i(M));
            e.e3(MIR_ADD, e.r(e.t0), e.r(e.t0), e.r(e.tcnt));
            e.br(MIR_BLT, Lgo, e.r(e.t0), e.i(0));
        } else {
            e.br(MIR_BLT, Lgo, e.r(e.tcnt), e.i(0));
        }
        e.e2(MIR_MOV, e.r(e.rep_left), e.i(1));
        if (M) {
            e.br(MIR_BGE, Lgo, e.r(e.tcnt), e.i(0));
            e.e2(MIR_MOV, e.r(e.t0), e.i(M - 1));
            e.e3(MIR_SUB, e.r(e.t0), e.r(e.t0), e.r(e.tcnt));
            e.e3(MIR_UDIV, e.r(e.rep_left), e.r(e.t0), e.i(M));
        }
        e.place(Lgo);
        e.rep_cycle_live = true;

        e.place(Ltop);
        emit_string_norep(e, c, op, false);
        e.e3(MIR_SUB, e.r(e.t0), e.r(e.GR(1)), e.i(1));
        if (c.asize32) e.set32(1, e.t0); else e.set16(1, e.t0);
        if (!e.st->fault_site_meta) {
            e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->reg[1], e.cpu), e.r(e.GR(1)));
            if (upd_si) e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->reg[6], e.cpu), e.r(e.GR(6)));
            if (upd_di) e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->reg[7], e.cpu), e.r(e.GR(7)));
        }
        e.e3(MIR_SUB, e.r(e.rep_left), e.r(e.rep_left), e.i(1));
        if (e.st->dynamic_timing && e.st->fault_site_meta) e.rep_checkpoint();
        const auto deadline_reached = [&](MIR_label_t reached) {
            if (c.asize32) e.e2(MIR_UEXT32, e.r(e.t0), e.r(e.GR(1)));
            else e.get16(1, e.t0);
            e.e3(MIR_SUB, e.r(e.t0), e.r(e.rep_entry), e.r(e.t0));
            e.e3(MIR_MUL, e.r(e.t0), e.r(e.t0), e.i(M));
            e.e3(MIR_ADD, e.r(e.t0), e.r(e.t0), e.r(e.gbudget));
            e.e3(MIR_ADD, e.r(e.t0), e.r(e.t0), e.i(pk));
            e.br(MIR_BGE, reached, e.r(e.t0), e.i(0));
        };
        if (is_cmp) {
            // repeat = repe ? ZF : !ZF.
            MIR_label_t Lnorep = e.lab();
            emit_cond_branch(e, repe ? 0x5 : 0x4, Lnorep); // REPE: ZF==0 stops; REPNE: ZF==1
            e.br(MIR_BEQ, Lstop, e.r(e.rep_left), e.i(0));
            e.jmp(Ltop);
            e.place(Lnorep);
            deadline_reached(Lyield_norw);
            e.jmp(Lcomplete);
        } else {
            e.br(MIR_BEQ, Lstop, e.r(e.rep_left), e.i(0));
            if (e.st->rep_bulk && rep_bulk_eligible(e, c, op)) emit_rep_bulk(e, c, op, Ltop, Lstop);
            e.jmp(Ltop);
        }
        e.place(Lstop);
        if (c.asize32) e.e2(MIR_UEXT32, e.r(e.t0), e.r(e.GR(1)));
        else e.get16(1, e.t0);
        e.br(MIR_BNE, Lyield, e.r(e.t0), e.i(0));
        deadline_reached(Lyield);
        e.jmp(Lcomplete);

        e.place(Lyield);
        e.e2(MIR_MOV, e.r(e.t5), e.i(1));
        e.jmp(Lcyc);
        e.place(Lyield_norw);
        e.e2(MIR_MOV, e.r(e.t5), e.i(2));
        e.jmp(Lcyc);
        e.place(Lcomplete);
        e.e2(MIR_MOV, e.r(e.t5), e.i(0));
        e.place(Lcyc);
        e.clear_staged_adj(rep_entry_staged_adj, e.t4);
        if (c.asize32) e.e2(MIR_UEXT32, e.r(e.t0), e.r(e.GR(1)));
        else e.get16(1, e.t0);
        e.e3(MIR_SUB, e.r(e.t0), e.r(e.rep_entry), e.r(e.t0));
        e.e3(MIR_MUL, e.r(e.t0), e.r(e.t0), e.i(M));
        MIR_label_t Lie = e.lab();
        e.br(MIR_BNE, Lie, e.r(e.t0), e.i(0));
        e.e2(MIR_MOV, e.r(e.t0), e.i(M));
        e.place(Lie);
        e.e2(MIR_MOV, e.r(e.tcnt), e.r(e.t0));
        MIR_label_t Lsidexit = e.lab(), Ldone = e.lab();
        e.br(MIR_BNE, Lsidexit, e.r(e.t5), e.i(0));
        e.e3(MIR_ADD, e.r(e.gbudget), e.r(e.gbudget), e.r(e.tcnt));
        e.charge(-M);
        e.jmp(Ldone);
        e.place(Lsidexit);
        e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->vbe, e.cpu), e.i(1));
        e.e3(MIR_ADD, e.r(e.t0), e.r(e.veip), e.i(static_cast<i64>(e.next_offset())));
        MIR_label_t Leip = e.lab();
        e.br(MIR_BNE, Leip, e.r(e.t5), e.i(1));
        MIR_label_t Lnrw = e.lab();
        if (!c.asize32) e.get16(1, e.t3);
        e.br(MIR_BEQ, Lnrw, e.r(c.asize32 ? e.GR(1) : e.t3), e.i(0));
        e.e3(MIR_ADD, e.r(e.t0), e.r(e.veip), e.i(static_cast<i64>(e.offs[e.k])));
        e.place(Lnrw);
        e.place(Leip);
        e.commit_deferred_nzcv(ectx::NZR_BOUNDARY);
        e.fstore_written();
        e.store_dirty_gregs();
        e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->eip, e.cpu), e.r(e.t0));
        e.e3(MIR_ADD, e.r(e.gbudget), e.r(e.gbudget), e.r(e.tcnt));
        e.charge(pk);
        e.store_boundary_cycles();
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_U32, e.L->ccret, e.cpu));
        e.e3(MIR_ADDS, e.r(e.t2), e.r(e.t2), e.i(static_cast<i64>(e.k + 1)));
        e.e2(MIR_MOV, e.m(MIR_T_U32, e.L->ccret, e.cpu), e.r(e.t2));
#endif
        e.mmx_spill(true);
        e.xmm_spill(true);
        e.x87_spill(true, true);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        e.e2(MIR_MOV, e.r(e.gret),
             e.m(MIR_T_I64, e.L->host_dispatch_forced_boundary, e.cpu));
#endif
        e.jmp(e.Lexit);
        e.place(Ldone);
        e.rep_cycle_live = false;
    }
