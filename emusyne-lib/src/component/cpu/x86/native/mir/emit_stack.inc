    static bool stack32(ectx &e) {
        const bool wide = (e.snap & C::NSM_SS32) != 0;
        e.req |= wide ? C::NSM_SS32 : C::NSM_SS16;
        return wide;
    }

    static void stack_offset(ectx &e, MIR_reg_t dst, i64 delta = 0) {
        e.e3(MIR_ADDS, e.r(dst), e.r(e.GR(4)), e.i(delta));
        if (!stack32(e)) e.e2(MIR_UEXT16, e.r(dst), e.r(dst));
    }

    static void stack_commit(ectx &e, MIR_reg_t value) {
        if (stack32(e)) e.set32(4, value);
        else e.set16(4, value);
    }

    static void emit_stack_push(ectx &e, MIR_reg_t valr, u32 size) {
        e.pin(4);
        stack_offset(e, e.tea, -static_cast<i64>(size));
        mem_write(e, SEG_SS, e.tea, size, valr, SK_CACHED);
        stack_commit(e, e.tea);
    }

    static void emit_stack_pop(ectx &e, MIR_reg_t dst, u32 size) {
        e.pin(4);
        stack_offset(e, e.tea);
        mem_read(e, SEG_SS, e.tea, size, dst, SK_CACHED);
        stack_offset(e, e.tea, size);
        stack_commit(e, e.tea);
    }

    static void emit_push32v(ectx &e, MIR_reg_t valr) {
        emit_stack_push(e, valr, 4);
    }

    static void emit_pop32(ectx &e, MIR_reg_t dst) {
        emit_stack_pop(e, dst, 4);
    }

    // POP r/m32: its destination is a second faultable access, and an ESP-based EA observes
    // post-pop ESP even though architectural ESP must remain at its entry value until that
    // destination has resolved and committed.
    static void emit_pop_rm32(ectx &e, const cell_t &c) {
        e.req |= C::NSM_SS32;
        const u32 rm = c.modrm & 7;
        e.pin(4);
        e.e2(MIR_MOV, e.r(e.tea), e.r(e.GR(4)));
        mem_read(e, SEG_SS, e.tea, 4, e.ores, SK_CACHED);
        sx32(e, e.ores);

        if (c.ea.is_reg) {
            if (rm == 4) {
                // POP ESP: the popped value replaces the ordinary post-pop pointer.
                e.set32(4, e.ores);
            } else {
                e.set32(rm, e.ores);
                e.e3(MIR_ADDS, e.r(e.tea), e.r(e.GR(4)), e.i(4));
                e.set32(4, e.tea);
            }
            return;
        }

        emit_ea(e, c);
        if (c.ea.address32 && c.ea.base == 4)
            e.e3(MIR_ADDS, e.r(e.tea), e.r(e.tea), e.i(4)); // POP's post-pop ESP rule
        mem_write_resolve(e, ea_seg(c), e.tea, 4);
        mem_write_commit(e, 4, e.ores);
        e.e3(MIR_ADDS, e.r(e.tea), e.r(e.GR(4)), e.i(4));
        e.set32(4, e.tea);
    }

    // Operand size selects the value width; SS.B independently selects SP/ESP arithmetic.
    static void emit_push16v(ectx &e, MIR_reg_t valr) {
        emit_stack_push(e, valr, 2);
    }

    static void emit_pop16(ectx &e, MIR_reg_t dst) {
        emit_stack_pop(e, dst, 2);
    }

    // PUSHF/PUSHFD requires IOPL=3 in VM86 only; RF/VM are absent because the architectural
    // masks exclude them.
    static void emit_pushf(ectx &e, const cell_t &c) {
        const u32 visible = c.osize32 ? C::traits::eflags_mask32 : C::traits::fmask16;
        const u32 fixed = c.osize32 ? 0x0002u : C::traits::ffixed16;
        e.e2(MIR_MOV, e.r(e.tval), e.i(fixed));

        const auto add_resident = [&](i64 offset, u32 bit) {
            if (!(visible & (1u << bit))) return;
            e.ldf_bit(offset, e.t0);
            if (bit) e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(bit));
            e.e3(MIR_OR, e.r(e.tval), e.r(e.tval), e.r(e.t0));
        };
        const auto add_memory = [&](i64 offset, u32 bit) {
            if (!(visible & (1u << bit))) return;
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, offset, e.cpu));
            if (bit) e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(bit));
            e.e3(MIR_OR, e.r(e.tval), e.r(e.tval), e.r(e.t0));
        };

        add_resident(e.L->f_cf, 0);
        add_resident(e.L->f_pf, 2);
        add_resident(e.L->f_af, 4);
        add_resident(e.L->f_zf, 6);
        add_resident(e.L->f_sf, 7);
        add_memory(e.L->f_tf, 8);
        add_memory(e.L->f_if, 9);
        add_memory(e.L->f_df, 10);
        add_resident(e.L->f_of, 11);
        if (visible & 0x00003000u) {
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->f_iopl, e.cpu));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(3));
            e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(12));
            e.e3(MIR_OR, e.r(e.tval), e.r(e.tval), e.r(e.t0));
        }
        add_memory(e.L->f_nt, 14);
        add_memory(e.L->f_ac, 18);
        add_memory(e.L->f_id, 21);

        if (e.nb->key.mode & 4u) e.req |= C::NSM_IOPL_OK;
        if (c.osize32) emit_push32v(e, e.tval);
        else emit_push16v(e, e.tval);
    }

    static void emit_popf(ectx &e, const cell_t &c) {
        if (e.nb->key.mode & 4u) e.req |= C::NSM_IOPL_OK; // VM86 POPF requires IOPL=3
        if (c.osize32) emit_pop32(e, e.tval);
        else emit_pop16(e, e.tval);

        // A 16-bit POPF writes only the low word of EFLAGS.
        u32 writable = c.osize32 ? C::traits::eflags_mask32
                                 : (C::traits::eflags_mask32 & 0xFFFFu);
        const bool protected_mode = (e.nb->key.mode & 2u) != 0;
        const u32 level = (e.nb->key.mode >> 3) & 3u;
        const u32 iopl = (e.nb->key.mode >> 5) & 3u;
        if (C::traits::isa386 && protected_mode) {
            if (level != 0) writable &= ~0x00003000u;
            if (level > iopl) writable &= ~0x00000200u;
        }
        emit_store_eflags(e, writable, level);
        emit_interrupt_window(e);
    }

    // IOPL is writable only at CPL0.
    static void emit_store_eflags(ectx &e, u32 writable, u32 level) {
        const auto bit = [&](u32 n, MIR_reg_t dst) {
            e.e3(MIR_URSH, e.r(dst), e.r(e.tval), e.i(n));
            e.e3(MIR_AND, e.r(dst), e.r(dst), e.i(1));
        };
        const auto store_flag = [&](i64 offset, u32 n) {
            if (!(writable & (1u << n))) return;
            bit(n, e.t0);
            e.stf(offset, e.t0);
        };
        const auto store_control = [&](i64 offset, u32 n) {
            if (!(writable & (1u << n))) return;
            bit(n, e.t0);
            e.e2(MIR_MOV, e.m(MIR_T_U8, offset, e.cpu), e.r(e.t0));
        };

        store_flag(e.L->f_cf, 0);
        if (writable & 0x00000004u) {
            bit(2, e.t0);
            e.e3(MIR_XOR, e.r(e.t0), e.r(e.t0), e.i(1));
            e.stf(e.L->f_pf, e.t0);
        }
        store_flag(e.L->f_af, 4);
        store_flag(e.L->f_zf, 6);
        store_flag(e.L->f_sf, 7);
        store_control(e.L->f_tf, 8);
        store_control(e.L->f_if, 9);
        store_control(e.L->f_df, 10);
        store_flag(e.L->f_of, 11);
        store_control(e.L->f_nt, 14);
        store_control(e.L->f_id, 21);

        if (writable & 0x00003000u) {
            e.e3(MIR_URSH, e.r(e.t0), e.r(e.tval), e.i(12));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(3));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->f_iopl, e.cpu), e.r(e.t0));
        }
        if (writable & 0x00040000u) {
            const bool ac_capability = level == 3; // CR0.AM && AC && CPL3
            if (ac_capability) e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U8, e.L->f_ac, e.cpu));
            bit(18, e.t0);
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->f_ac, e.cpu), e.r(e.t0));
            if (ac_capability) {
                MIR_label_t Lsame = e.lab();
                e.br(MIR_BEQ, Lsame, e.r(e.t5), e.r(e.t0));
                e.e2(MIR_MOV, e.r(e.t4), e.m(MIR_T_U32, e.L->cr0, e.cpu));
                e.e3(MIR_AND, e.r(e.t4), e.r(e.t4), e.i(1u << 18));
                e.br(MIR_BEQ, Lsame, e.r(e.t4), e.i(0));
                e.call_direct_rv0(reinterpret_cast<const void *>(&h_mask_refresh), e.t0);
                e.place(Lsame);
            }
        }
    }

    static void emit_interrupt_window(ectx &e) {
        MIR_label_t Lno_irq = e.lab();
        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->pin_intr, e.cpu));
        e.e2(MIR_MOV, e.r(e.t4), e.m(MIR_T_U8, e.L->f_if, e.cpu));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t4));
        e.e2(MIR_MOV, e.r(e.t4), e.m(MIR_T_U8, e.L->interrupt_inhibit, e.cpu));
        e.e3(MIR_XOR, e.r(e.t4), e.r(e.t4), e.i(1));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t4));
        e.e2(MIR_MOV, e.r(e.t4), e.m(MIR_T_U8, e.L->pin_nmi, e.cpu));
        e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.r(e.t4));
        e.br(MIR_BEQ, Lno_irq, e.r(e.t0), e.i(0));
        e.call_direct_rv0(reinterpret_cast<const void *>(&h_irq_boundary), e.t0);
        e.place(Lno_irq);
    }

    static void emit_iret(ectx &e, native_block *nb, const cell_t &c) {
        const u32 mode = e.nb->key.mode;
        const u32 level = (mode >> 3) & 3u, iopl = (mode >> 5) & 3u;
        const bool native = C::traits::isa386 && c.osize32 && (mode & 2u) && !(mode & 4u) &&
                            (e.snap & C::NSM_SS32);
        MIR_label_t Lslow = e.lab(), Ldone = e.lab();
        e.commit_deferred_nzcv();
        if (native) {
            e.req |= C::NSM_SS32;
            const auto reg = [&](const char *) { return e.temp(MIR_T_I64); };
            const MIR_reg_t eip = reg("eip"), cs = reg("cs"), fl = reg("fl");
            const MIR_reg_t lo = reg("lo"), hi = reg("hi"), limit = reg("limit");
            e.pin(4);
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->f_nt, e.cpu));
            e.br(MIR_BNE, Lslow, e.r(e.t0), e.i(0)); // a task return
            const MIR_reg_t frame[3]{eip, cs, fl};
            for (u32 n = 0; n < 3; ++n) {
                e.e3(MIR_ADDS, e.r(e.tea), e.r(e.GR(4)), e.i(4 * n));
                mem_read(e, SEG_SS, e.tea, 4, frame[n], SK_CACHED);
            }
            if (level == 0) { // VM in the image at CPL0: a return to V86
                e.e3(MIR_AND, e.r(e.t0), e.r(fl), e.i(0x00020000));
                e.br(MIR_BNE, Lslow, e.r(e.t0), e.i(0));
            }
            // The same selector, so the same privilege; a null one is never the live CS.
            e.e3(MIR_AND, e.r(cs), e.r(cs), e.i(0xFFFF));
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U16, e.L->segsel[SEG_CS], e.cpu));
            e.br(MIR_BNE, Lslow, e.r(cs), e.r(e.t0));
            e.e3(MIR_AND, e.r(e.t0), e.r(cs), e.i(3));
            e.br(MIR_BNE, Lslow, e.r(e.t0), e.i(level));
            e.e3(MIR_AND, e.r(e.t0), e.r(cs), e.i(0xFFFC));
            e.br(MIR_BEQ, Lslow, e.r(e.t0), e.i(0));
            MIR_label_t Ltable_ldt = e.lab(), Ltable_ready = e.lab();
            e.e3(MIR_AND, e.r(e.t0), e.r(cs), e.i(4));
            e.br(MIR_BNE, Ltable_ldt, e.r(e.t0), e.i(0));
            e.e2(MIR_MOV, e.r(e.taddr), e.m(MIR_T_U32, e.L->gdtr_base, e.cpu));
            e.e2(MIR_MOV, e.r(e.tval), e.m(MIR_T_U16, e.L->gdtr_limit, e.cpu));
            e.jmp(Ltable_ready);
            e.place(Ltable_ldt);
            e.e2(MIR_MOV, e.r(e.taddr), e.m(MIR_T_U32, e.L->ldtr_base, e.cpu));
            e.e2(MIR_MOV, e.r(e.tval), e.m(MIR_T_U32, e.L->ldtr_limit, e.cpu));
            e.place(Ltable_ready);
            e.e3(MIR_AND, e.r(e.t0), e.r(cs), e.i(0xFFF8));
            e.e3(MIR_ADD, e.r(e.t1), e.r(e.t0), e.i(7));
            e.br(MIR_UBGT, Lslow, e.r(e.t1), e.r(e.tval));
            e.e3(MIR_ADD, e.r(e.taddr), e.r(e.taddr), e.r(e.t0));
            e.e2(MIR_UEXT32, e.r(e.taddr), e.r(e.taddr));
            emit_system_desc_hit(e, e.taddr, lo, hi, Lslow);
            // Present, a code segment, S and executable, accessed; a conforming one needs
            // DPL <= RPL, a nonconforming one DPL == RPL.
            e.e3(MIR_URSH, e.r(e.t1), e.r(hi), e.i(8));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t1), e.i(0x99));
            e.br(MIR_BNE, Lslow, e.r(e.t0), e.i(0x99));
            e.e3(MIR_URSH, e.r(e.t2), e.r(e.t1), e.i(5));
            e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(3)); // DPL
            MIR_label_t Lnonconforming = e.lab(), Lprivileged = e.lab();
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t1), e.i(0x04));
            e.br(MIR_BEQ, Lnonconforming, e.r(e.t0), e.i(0));
            e.br(MIR_UBGT, Lslow, e.r(e.t2), e.i(level));
            e.jmp(Lprivileged);
            e.place(Lnonconforming);
            e.br(MIR_BNE, Lslow, e.r(e.t2), e.i(level));
            e.place(Lprivileged);
            e.e3(MIR_URSH, e.r(e.t0), e.r(lo), e.i(16));
            e.e3(MIR_AND, e.r(e.t1), e.r(hi), e.i(0xFF));
            e.e3(MIR_LSH, e.r(e.t1), e.r(e.t1), e.i(16));
            e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.r(e.t1));
            e.e3(MIR_AND, e.r(e.t1), e.r(hi), e.i(0xFF000000));
            e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.r(e.t1)); // base
            e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_U32, e.sgd(SEG_CS, e.L->sg_base), e.cpu));
            e.br(MIR_BNE, Lslow, e.r(e.t0), e.r(e.t1));
            MIR_label_t Lbyte_granular = e.lab();
            e.e3(MIR_AND, e.r(limit), e.r(lo), e.i(0xFFFF));
            e.e3(MIR_AND, e.r(e.t0), e.r(hi), e.i(0x000F0000));
            e.e3(MIR_OR, e.r(limit), e.r(limit), e.r(e.t0));
            e.e3(MIR_AND, e.r(e.t0), e.r(hi), e.i(1 << 23));
            e.br(MIR_BEQ, Lbyte_granular, e.r(e.t0), e.i(0));
            e.e3(MIR_LSH, e.r(limit), e.r(limit), e.i(12));
            e.e3(MIR_OR, e.r(limit), e.r(limit), e.i(0xFFF));
            e.place(Lbyte_granular);
            e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_U32, e.sgd(SEG_CS, e.L->sg_limit), e.cpu));
            e.br(MIR_BNE, Lslow, e.r(limit), e.r(e.t1));
            e.e3(MIR_URSH, e.r(e.t0), e.r(hi), e.i(22));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1));
            e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_U8, e.sgd(SEG_CS, e.L->sg_db), e.cpu));
            e.br(MIR_BNE, Lslow, e.r(e.t0), e.r(e.t1));
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.sgd(SEG_CS, e.L->sg_wr), e.cpu));
            e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_U8, e.sgd(SEG_CS, e.L->sg_ed), e.cpu));
            e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.r(e.t1));
            e.br(MIR_BNE, Lslow, e.r(e.t0), e.i(0));
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.sgd(SEG_CS, e.L->sg_valid), e.cpu));
            e.br(MIR_BEQ, Lslow, e.r(e.t0), e.i(0));
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.sgd(SEG_CS, e.L->sg_pl), e.cpu));
            e.br(MIR_BNE, Lslow, e.r(e.t0), e.i(level));
            e.e2(MIR_UEXT32, e.r(eip), e.r(eip));
            e.br(MIR_UBGT, Lslow, e.r(eip), e.r(limit)); // #GP

            // RF too: it survives through the next instruction.
            e.e3(MIR_ADDS, e.r(e.tea), e.r(e.GR(4)), e.i(12));
            e.set32(4, e.tea);
            store_eip_reg(e, eip);
            u32 writable = C::traits::eflags_mask32;
            if (level != 0) writable &= ~0x00003000u;
            if (level > iopl) writable &= ~0x00000200u;
            e.e2(MIR_MOV, e.r(e.tval), e.r(fl));
            emit_store_eflags(e, writable, level);
            e.e3(MIR_URSH, e.r(e.t0), e.r(fl), e.i(16));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->f_rf, e.cpu), e.r(e.t0));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->rf_pending, e.cpu), e.r(e.t0));
            emit_interrupt_window(e);
            e.charge(static_cast<i64>(10 - 7) * e.st->instruction_tick_scale);
            e.jmp(Ldone);
        }
        e.place(Lslow);
        e.stage_fault(true, false);
        e.e3(MIR_ADD, e.r(e.t5), e.r(e.veip), e.i(e.offs[e.k]));
        e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->eip, e.cpu), e.r(e.t5));
        e.gpr_full_helper_release();
        e.call_rv2(reinterpret_cast<const void *>(&h_exec_cell), e.p_r, e.t0,
                   e.i(reinterpret_cast<i64>(&nb->cells[e.k])), e.i(e.k), false, true);
        e.x87_host_control_clean = false;
        e.finish_fault_helper();
        e.reload_after_exec_cell();
        e.gpr_full_helper_acquire();
        e.fload_all();
        e.mmx_ready = false;
        MIR_label_t Lok = e.lab();
        e.br(MIR_BEQ, Lok, e.r(e.t0), e.i(0));
        e.x87_exit_top_fix();
        e.jmp(e.Lexit);
        e.place(Lok);
#if X86_JIT_PC_RESIDENT
        e.e2(MIR_MOV, e.r(e.gpc), e.m(MIR_T_U32, e.L->eip, e.cpu));
#endif
        e.place(Ldone);
        e.did_eip = true;
    }

    static void emit_pusha_popa(ectx &e, const cell_t &c) {
        static constexpr u8 order[8] = {7, 6, 5, 4, 3, 2, 1, 0};
        const bool push = c.opcode == 0x60;
        const u32 width = c.osize32 ? 4 : 2;
        const u32 frame = width * 8;
        e.req |= C::NSM_SS32;
        e.pin(4);
        for (u32 n = 0; n < 8; n++) {
            if (push) {
                // Bottom-up frame order: [new ESP+0] is DI/EDI and [new ESP+7*w] AX/EAX.
                e.e3(MIR_SUBS, e.r(e.tea), e.r(e.GR(4)), e.i(frame - n * width));
                if (c.osize32) {
                    e.e2(MIR_MOV, e.r(e.tval), e.r(e.GR(order[n])));
                } else {
                    e.e3(MIR_AND, e.r(e.tval), e.r(e.GR(order[n])), e.i(0xFFFF));
                }
                mem_write(e, SEG_SS, e.tea, width, e.tval, SK_CACHED);
            } else {
                e.e3(MIR_ADD, e.r(e.tea), e.r(e.GR(4)), e.i(n * width));
                mem_read(e, SEG_SS, e.tea, width, e.ores, SK_CACHED);
                if (n == 3) continue; // architectural SP/ESP slot is read but discarded
                if (c.osize32) {
                    sx32(e, e.ores);
                    e.set32(order[n], e.ores);
                } else {
                    e.set16(order[n], e.ores);
                }
            }
        }
        e.e3(push ? MIR_SUBS : MIR_ADDS, e.r(e.tea), e.r(e.GR(4)), e.i(frame));
        e.set32(4, e.tea);
    }
