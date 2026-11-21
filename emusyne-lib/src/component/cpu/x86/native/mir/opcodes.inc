
    // IMUL only defines CF/OF. P6 preserves undefined SZPA.
    static void emit_imul32(ectx &e, native_block *nb, u32 reg, MIR_reg_t a, MIR_reg_t b) {
        e.e3(MIR_MUL, e.r(e.t1), e.r(a), e.r(b));
        e.set32(reg, e.t1);
        e.e2(MIR_EXT32, e.r(e.t2), e.r(e.t1));
        e.e3(MIR_NE, e.r(e.t3), e.r(e.t1), e.r(e.t2)); // CF/OF = (product != sext32(low32))
        e.stf(e.L->f_cf, e.t3);
        e.stf(e.L->f_of, e.t3);
        if constexpr (!C::traits::isa686) {
            e.e3(MIR_URSH, e.r(e.t4), e.r(e.t1), e.i(32));
            e.szp(e.t4, 32);
            e.stf_imm(e.L->f_af, 1);
        }
    }

    // osize16 2/3-operand IMUL 0F AF, 69, 6B: dest is the low 16 of the product, CF/OF set
    // when it doesn't fit signed-16.
    static void emit_imul16(ectx &e, u32 reg, MIR_reg_t a, MIR_reg_t b) {
        e.e3(MIR_MUL, e.r(e.t1), e.r(a), e.r(b));
        e.set16(reg, e.t1);
        e.e2(MIR_EXT16, e.r(e.t2), e.r(e.t1));
        e.e3(MIR_NE, e.r(e.t3), e.r(e.t1), e.r(e.t2)); // CF/OF = product != sext16(low16)
        e.stf(e.L->f_cf, e.t3);
        e.stf(e.L->f_of, e.t3);
        if constexpr (!C::traits::isa686) {
            e.e3(MIR_URSH, e.r(e.t4), e.r(e.t1), e.i(16));
            e.e3(MIR_AND, e.r(e.t4), e.r(e.t4), e.i(0xFFFF));
            e.szp(e.t4, 16);
            e.stf_imm(e.L->f_af, 1);
        }
    }

    static void load_rm32_sx(ectx &e, const cell_t &c, MIR_reg_t dst) {
        if (c.ea.is_reg) { e.e2(MIR_MOV, e.r(dst), e.r(e.GR(c.modrm & 7))); return; }
        emit_ea(e, c);
        mem_read(e, ea_seg(c), e.tea, 4, dst, SK_CACHED);
        sx32(e, dst);
    }

    static void load_rm16_sx(ectx &e, const cell_t &c, MIR_reg_t dst) {
        if (c.ea.is_reg) { e.e2(MIR_EXT16, e.r(dst), e.r(e.GR(c.modrm & 7))); return; }
        emit_ea(e, c);
        mem_read(e, ea_seg(c), e.tea, 2, dst, SK_CACHED);
        e.e2(MIR_EXT16, e.r(dst), e.r(dst));
    }

    // F7 osize32 MUL sub 4 / IMUL sub 5: EDX:EAX = EAX * rm; CF/OF from the high half: MUL
    // nonzero, IMUL doesn't fit signed 32. P6 preserves undefined SZPA; older models retain
    // SF/ZF/PF from EDX and AF=1.
    static void emit_muldiv32(ectx &e, const cell_t &c, u32 sub) {
        MIR_reg_t rm = e.ob;
        if (c.ea.is_reg) {
            if (sub == 4) e.e2(MIR_UEXT32, e.r(rm), e.r(e.GR(c.modrm & 7)));
            else e.e2(MIR_MOV, e.r(rm), e.r(e.GR(c.modrm & 7)));
        } else {
            emit_ea(e, c);
            mem_read(e, ea_seg(c), e.tea, 4, rm, SK_CACHED);
            e.e2(sub == 4 ? MIR_UEXT32 : MIR_EXT32, e.r(rm), e.r(rm));
        }
        e.e2(sub == 4 ? MIR_UEXT32 : MIR_EXT32, e.r(e.oa), e.r(e.GR(0)));
        e.e3(MIR_MUL, e.r(e.t1), e.r(e.oa), e.r(rm));
        e.e3(MIR_URSH, e.r(e.t2), e.r(e.t1), e.i(32));
        if (sub == 4) { // MUL: CF/OF = EDX != 0
            e.e3(MIR_NE, e.r(e.t3), e.r(e.t2), e.i(0));
        } else { // IMUL: CF/OF = product != sext32(low)
            e.e2(MIR_EXT32, e.r(e.t4), e.r(e.t1));
            e.e3(MIR_NE, e.r(e.t3), e.r(e.t1), e.r(e.t4));
        }
        e.set32(0, e.t1); // EAX = low 32
        e.set32(2, e.t2); // EDX = high 32
        e.stf(e.L->f_cf, e.t3);
        e.stf(e.L->f_of, e.t3);
        if constexpr (!C::traits::isa686) {
            e.szp(e.t2, 32);
            e.stf_imm(e.L->f_af, 1);
        }
    }

    // F6 / F7 osize16 MUL sub 4 / IMUL sub 5: the accumulator is AL/AX, the result AX or DX:AX,
    // CF=OF on narrow overflow, and undefined SZPA preserved on P6. Older models take SF/ZF/PF
    // from the HIGH half, AH / DX, with AF=1.
    static void emit_muldiv_bw(ectx &e, const cell_t &c, u32 sub, u32 width) {
        const bool sign = (sub == 5);
        const MIR_insn_code_t zext = width == 8 ? MIR_UEXT8 : MIR_UEXT16;
        const MIR_insn_code_t sext = width == 8 ? MIR_EXT8 : MIR_EXT16;
        MIR_reg_t rm = e.ob;
        if (c.ea.is_reg) {
            if (width == 8) e.get8(c.modrm & 7, rm); else e.get16(c.modrm & 7, rm);
        } else {
            emit_ea(e, c);
            mem_read(e, ea_seg(c), e.tea, width / 8, rm, SK_CACHED);
        }
        e.e2(sign ? sext : zext, e.r(rm), e.r(rm));
        MIR_reg_t a = e.oa;
        if (width == 8) e.get8(0, a); else e.get16(0, a);
        e.e2(sign ? sext : zext, e.r(a), e.r(a));
        e.e3(MIR_MUL, e.r(e.t1), e.r(a), e.r(rm));
        e.e3(MIR_URSH, e.r(e.t2), e.r(e.t1), e.i(width));
        e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i((1ll << width) - 1));
        if (sub == 4) { // MUL: CF/OF = high half nonzero
            e.e3(MIR_NE, e.r(e.t3), e.r(e.t2), e.i(0));
        } else { // IMUL: CF/OF = product != sext(low)
            e.e2(sext, e.r(e.t4), e.r(e.t1));
            e.e3(MIR_NE, e.r(e.t3), e.r(e.t1), e.r(e.t4));
        }
        e.set16(0, e.t1); // AX = low 16
        if (width == 16) e.set16(2, e.t2); // word: DX = high 16
        e.stf(e.L->f_cf, e.t3);
        e.stf(e.L->f_of, e.t3);
        if constexpr (!C::traits::isa686) {
            e.szp(e.t2, width);
            e.stf_imm(e.L->f_af, 1);
        }
    }

    // F7 osize32 DIV sub 6 / IDIV sub 7: dividend EDX:EAX / rm -> EAX=q, EDX=r. #DE conditions:
    // divisor 0, quotient out of 32-bit range.
    static void emit_div32(ectx &e, const cell_t &c, u32 sub, u32 k) {
        const bool sign = (sub == 7);
#if defined(PC_CI_RUNTIME_PROFILES)
        e.div_census_bump(&e.st->sc_div[sign ? 5 : 4]);
#endif
        MIR_label_t Lfault = e.lab(), Ldone = e.lab();
        if (c.ea.is_reg) e.e2(MIR_UEXT32, e.r(e.t3), e.r(e.GR(c.modrm & 7)));
        else { emit_ea(e, c); mem_read(e, ea_seg(c), e.tea, 4, e.t3, SK_CACHED);
               e.e2(MIR_UEXT32, e.r(e.t3), e.r(e.t3)); }
        e.br(MIR_BEQ, Lfault, e.r(e.t3), e.i(0)); // divisor == 0 -> #DE
        e.e2(MIR_UEXT32, e.r(e.t1), e.r(e.GR(2))); // EDX_z
        e.e3(MIR_LSH, e.r(e.t1), e.r(e.t1), e.i(32));
        e.e2(MIR_UEXT32, e.r(e.oa), e.r(e.GR(0))); // EAX_z
        e.e3(MIR_OR, e.r(e.t1), e.r(e.t1), e.r(e.oa));
        if (!sign) {
            e.e3(MIR_UDIV, e.r(e.t4), e.r(e.t1), e.r(e.t3));
            e.e3(MIR_UMOD, e.r(e.t5), e.r(e.t1), e.r(e.t3)); // r
            e.e3(MIR_URSH, e.r(e.oa), e.r(e.t4), e.i(32));
            e.br(MIR_BNE, Lfault, e.r(e.oa), e.i(0)); // q > 0xFFFFFFFF -> #DE
        } else {
            e.e2(MIR_EXT32, e.r(e.t2), e.r(e.t3));
            // dividend == INT64_MIN && divisor == -1 -> #DE, x86 overflows too
            MIR_label_t Lsafe = e.lab();
            e.e3(MIR_NE, e.r(e.oa), e.r(e.t2), e.i(-1));
            e.br(MIR_BNE, Lsafe, e.r(e.oa), e.i(0));
            e.e3(MIR_NE, e.r(e.oa), e.r(e.t1), e.i(static_cast<i64>(0x8000000000000000ull)));
            e.br(MIR_BEQ, Lfault, e.r(e.oa), e.i(0));
            e.place(Lsafe);
            e.e3(MIR_DIV, e.r(e.t4), e.r(e.t1), e.r(e.t2));
            e.e3(MIR_MOD, e.r(e.t5), e.r(e.t1), e.r(e.t2));
            // overflow: q > INT32_MAX || q < INT32_MIN
            e.e3(MIR_GT, e.r(e.oa), e.r(e.t4), e.i(2147483647ll));
            e.br(MIR_BNE, Lfault, e.r(e.oa), e.i(0));
            e.e3(MIR_LT, e.r(e.oa), e.r(e.t4), e.i(-2147483648ll));
            e.br(MIR_BNE, Lfault, e.r(e.oa), e.i(0));
        }
        e.set32(0, e.t4); // EAX = q
        e.set32(2, e.t5); // EDX = r
        e.stf_imm(e.L->f_af, 1);
        e.jmp(Ldone);
        e.place(Lfault);
        {
            const typename ectx::noreturn_arm arm(e);
            e.stage_fault();
            e.e3(MIR_ADD, e.r(e.t5), e.r(e.veip), e.i(e.offs[k]));
            e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->eip, e.cpu), e.r(e.t5));
            e.call_rv0(reinterpret_cast<const void *>(&h_div_de), e.p_r0, e.t0);
            e.jmp(e.Lexit);
        }
        e.place(Ldone);
    }

    // F6 / F7 osize16 unsigned DIV sub 6. #DE: divisor==0 or quotient overflow;
    // dividend = AX or DX:AX.
    static void emit_div286u(ectx &e, const cell_t &c, u32 bits, u32 k) {
#if defined(PC_CI_RUNTIME_PROFILES)
        e.div_census_bump(&e.st->sc_div[bits == 8 ? 0 : 2]);
#endif
        const i64 HB = bits;
        const i64 M = bits == 16 ? 0xFFFFFFFFll : 0xFFFFll;
        const i64 TOP = bits == 16 ? 0x80000000ll : 0x8000ll;
        const i64 mask = (1ll << bits) - 1;
        MIR_reg_t divr = e.t2;
        if (c.ea.is_reg) { if (bits == 8) e.get8(c.modrm & 7, divr); else e.get16(c.modrm & 7, divr); }
        else { emit_ea(e, c); mem_read(e, ea_seg(c), e.tea, bits / 8, divr, SK_CACHED);
               e.e3(MIR_AND, e.r(divr), e.r(divr), e.i(mask)); }
        MIR_reg_t ax = e.t1;
        if (bits == 8) e.e3(MIR_AND, e.r(ax), e.r(e.GR(0)), e.i(0xFFFF));
        else {
            e.e3(MIR_AND, e.r(e.t0), e.r(e.GR(2)), e.i(0xFFFF));
            e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(16));
            e.e3(MIR_AND, e.r(ax), e.r(e.GR(0)), e.i(0xFFFF));
            e.e3(MIR_OR, e.r(ax), e.r(ax), e.r(e.t0));
        }
        MIR_reg_t divhb = e.t3;
        e.e3(MIR_LSH, e.r(divhb), e.r(divr), e.i(HB));
        MIR_label_t Lfault = e.lab(), Ldone = e.lab();
        e.br(MIR_BEQ, Lfault, e.r(divr), e.i(0)); // divide by zero
        e.e3(MIR_UGE, e.r(e.oa), e.r(ax), e.r(divhb));
        e.br(MIR_BNE, Lfault, e.r(e.oa), e.i(0));
        MIR_reg_t carry = e.t4, i = e.t5;
        e.e2(MIR_MOV, e.r(carry), e.i(0));
        e.e2(MIR_MOV, e.r(i), e.i(0));
        MIR_label_t Lloop = e.lab(), Lend = e.lab();
        e.place(Lloop);
        e.br(MIR_UBGE, Lend, e.r(i), e.i(HB));
        MIR_label_t Lskip = e.lab(), Ldo = e.lab();
        e.e3(MIR_UGE, e.r(e.ob), e.r(ax), e.r(divhb));
        e.br(MIR_BNE, Ldo, e.r(e.ob), e.i(0));
        e.br(MIR_BEQ, Lskip, e.r(carry), e.i(0));
        e.place(Ldo);
        e.e3(MIR_SUB, e.r(ax), e.r(ax), e.r(divhb));
        e.e3(MIR_OR, e.r(ax), e.r(ax), e.i(1));
        e.place(Lskip);
        e.e3(MIR_AND, e.r(e.ob), e.r(ax), e.i(TOP));
        e.e3(MIR_NE, e.r(carry), e.r(e.ob), e.i(0));
        e.e3(MIR_LSH, e.r(ax), e.r(ax), e.i(1));
        e.e3(MIR_AND, e.r(ax), e.r(ax), e.i(M));
        e.e3(MIR_ADD, e.r(i), e.r(i), e.i(1));
        e.jmp(Lloop);
        e.place(Lend);
        e.e3(MIR_URSH, e.r(e.ob), e.r(ax), e.i(HB));
        e.e3(MIR_AND, e.r(e.ob), e.r(e.ob), e.i(mask));
        e.e3(MIR_ULT, e.r(e.t0), e.r(e.ob), e.r(divr));
        e.stf(e.L->f_cf, e.t0);
        e.stf(e.L->f_of, e.t0);
        e.stf_imm(e.L->f_af, 1);
        MIR_label_t Lskip2 = e.lab(), Ldo2 = e.lab();
        e.e3(MIR_UGE, e.r(e.ob), e.r(ax), e.r(divhb));
        e.br(MIR_BNE, Ldo2, e.r(e.ob), e.i(0));
        e.br(MIR_BEQ, Lskip2, e.r(carry), e.i(0));
        e.place(Ldo2);
        e.e3(MIR_SUB, e.r(ax), e.r(ax), e.r(divhb));
        e.e3(MIR_OR, e.r(ax), e.r(ax), e.i(1));
        e.place(Lskip2);
        e.e3(MIR_URSH, e.r(e.t0), e.r(ax), e.i(HB));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(mask));
        e.e3(MIR_AND, e.r(e.ob), e.r(e.t0), e.i(0xFF));
        e.stf(e.L->f_pf, e.ob);
        e.e3(MIR_EQ, e.r(e.ob), e.r(e.t0), e.i(0));
        e.stf(e.L->f_zf, e.ob);
        e.e3(MIR_AND, e.r(e.ob), e.r(ax), e.i(TOP));
        e.e3(MIR_NE, e.r(e.ob), e.r(e.ob), e.i(0));
        e.stf(e.L->f_sf, e.ob);
        if (bits == 8) {
            e.e3(MIR_AND, e.r(e.ob), e.r(ax), e.i(0xFF));
            e.e3(MIR_LSH, e.r(e.t5), e.r(e.t0), e.i(8));
            e.e3(MIR_OR, e.r(e.ob), e.r(e.ob), e.r(e.t5));
            e.set16(0, e.ob);
        } else {
            e.set16(0, ax);
            e.set16(2, e.t0);
        }
        e.jmp(Ldone);
        e.place(Lfault);
        {
            const typename ectx::noreturn_arm arm(e);
            e.stage_fault();
            e.e3(MIR_ADD, e.r(e.t5), e.r(e.veip), e.i(e.offs[k]));
            e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->eip, e.cpu), e.r(e.t5));
            e.call_rv0(reinterpret_cast<const void *>(&h_div_de), e.p_r0, e.t0);
            e.jmp(e.Lexit);
        }
        e.place(Ldone);
    }

    // F6 / F7 osize16 SIGNED IDIV sub 7.
    static void emit_div286s(ectx &e, const cell_t &c, u32 bits, u32 k) {
#if defined(PC_CI_RUNTIME_PROFILES)
        e.div_census_bump(&e.st->sc_div[bits == 8 ? 1 : 3]);
#endif
        const i64 HB = bits;
        const i64 M = (1ll << (2 * bits)) - 1;
        const i64 HM = (1ll << bits) - 1;
        const i64 SBIT = 1ll << (bits - 1);
        const i64 TOP = 1ll << (2 * bits - 1);
        MIR_reg_t divisor = e.t2, odv = e.t3, ax = e.t1;
        if (c.ea.is_reg) { if (bits == 8) e.get8(c.modrm & 7, divisor); else e.get16(c.modrm & 7, divisor); }
        else { emit_ea(e, c); mem_read(e, ea_seg(c), e.tea, bits / 8, divisor, SK_CACHED);
               e.e3(MIR_AND, e.r(divisor), e.r(divisor), e.i(HM)); }
        e.e2(MIR_MOV, e.r(odv), e.r(divisor));
        e.e3(MIR_AND, e.r(e.ob), e.r(divisor), e.i(SBIT));
        e.e3(MIR_NE, e.r(e.ob), e.r(e.ob), e.i(0));
        if (bits == 8) e.e3(MIR_AND, e.r(ax), e.r(e.GR(0)), e.i(0xFFFF));
        else {
            e.e3(MIR_AND, e.r(e.t0), e.r(e.GR(2)), e.i(0xFFFF));
            e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(16));
            e.e3(MIR_AND, e.r(ax), e.r(e.GR(0)), e.i(0xFFFF));
            e.e3(MIR_OR, e.r(ax), e.r(ax), e.r(e.t0));
        }
        e.e3(MIR_AND, e.r(e.oa), e.r(ax), e.i(TOP));
        e.e3(MIR_NE, e.r(e.oa), e.r(e.oa), e.i(0));
        MIR_label_t Lndv = e.lab();
        e.br(MIR_BEQ, Lndv, e.r(e.ob), e.i(0));
        e.e2(MIR_MOV, e.r(e.t0), e.i(0));
        e.e3(MIR_SUB, e.r(divisor), e.r(e.t0), e.r(divisor));
        e.e3(MIR_AND, e.r(divisor), e.r(divisor), e.i(HM));
        e.place(Lndv);
        MIR_label_t Lndd = e.lab();
        e.br(MIR_BEQ, Lndd, e.r(e.oa), e.i(0));
        e.e3(MIR_XOR, e.r(ax), e.r(ax), e.i(-1));
        e.e3(MIR_AND, e.r(ax), e.r(ax), e.i(M));
        e.place(Lndd);
        e.e3(MIR_LSH, e.r(e.t4), e.r(divisor), e.i(HB));
        e.e3(MIR_SUB, e.r(e.t4), e.r(e.t4), e.i(1));
        e.e3(MIR_LSH, e.r(e.t0), e.r(divisor), e.i(HB - 1));
        if constexpr (cpu_traits<V>::isa686) {
            e.e3(MIR_XOR, e.r(e.t5), e.r(e.oa), e.r(e.ob));
            e.e3(MIR_MUL, e.r(e.t5), e.r(e.t5), e.r(divisor));
            e.e3(MIR_ADD, e.r(e.t0), e.r(e.t0), e.r(e.t5));
            e.e3(MIR_ADD, e.r(e.t5), e.r(ax), e.r(e.oa));
            e.e3(MIR_UGE, e.r(e.ores), e.r(e.t5), e.r(e.t0));
        } else {
            e.e3(MIR_UGE, e.r(e.ores), e.r(ax), e.r(e.t0));
        }
        MIR_reg_t i = e.t5;
        e.e2(MIR_MOV, e.r(i), e.i(0));
        MIR_label_t Lloop = e.lab(), Lend = e.lab();
        e.place(Lloop);
        e.br(MIR_UBGE, Lend, e.r(i), e.i(HB));
        e.e3(MIR_LSH, e.r(ax), e.r(ax), e.i(1));
        e.e3(MIR_AND, e.r(ax), e.r(ax), e.i(M));
        MIR_label_t Lng = e.lab();
        e.e3(MIR_UGT, e.r(e.t0), e.r(ax), e.r(e.t4));
        e.br(MIR_BEQ, Lng, e.r(e.t0), e.i(0));
        e.e3(MIR_SUB, e.r(ax), e.r(ax), e.r(e.t4));
        e.place(Lng);
        e.e3(MIR_ADD, e.r(i), e.r(i), e.i(1));
        e.jmp(Lloop);
        e.place(Lend);
        MIR_reg_t q = e.t5, rem = e.t0;
        e.e3(MIR_AND, e.r(q), e.r(ax), e.i(HM));
        e.e3(MIR_URSH, e.r(rem), e.r(ax), e.i(HB));
        e.e3(MIR_AND, e.r(rem), e.r(rem), e.i(HM));
        e.stf_imm(e.L->f_af, 1);
        MIR_reg_t rb = e.t1;
        e.e3(MIR_AND, e.r(rb), e.r(rem), e.i(HM));
        MIR_label_t Lrb = e.lab();
        e.br(MIR_BEQ, Lrb, e.r(e.oa), e.i(0));
        e.e3(MIR_XOR, e.r(rb), e.r(rem), e.i(-1));
        e.e3(MIR_AND, e.r(rb), e.r(rb), e.i(HM));
        e.place(Lrb);
        e.e3(MIR_AND, e.r(e.t4), e.r(rb), e.i(0xFF));   e.stf(e.L->f_pf, e.t4);
        e.e3(MIR_EQ, e.r(e.t4), e.r(rb), e.i(0));       e.stf(e.L->f_zf, e.t4);
        e.e3(MIR_AND, e.r(e.t4), e.r(rb), e.i(SBIT));
        e.e3(MIR_NE, e.r(e.t4), e.r(e.t4), e.i(0));     e.stf(e.L->f_sf, e.t4);
        e.e3(MIR_AND, e.r(rb), e.r(rem), e.i(HM));
        MIR_label_t Lrb2 = e.lab();
        e.br(MIR_BEQ, Lrb2, e.r(e.ob), e.i(0));
        e.e3(MIR_XOR, e.r(rb), e.r(rem), e.i(-1));
        e.e3(MIR_AND, e.r(rb), e.r(rb), e.i(HM));
        e.place(Lrb2);
        e.e3(MIR_ULT, e.r(e.t4), e.r(rb), e.r(odv));
        e.stf(e.L->f_cf, e.t4);
        e.stf(e.L->f_of, e.t4);
        MIR_label_t Lnd1 = e.lab();
        e.br(MIR_BEQ, Lnd1, e.r(e.oa), e.i(0));
        e.e3(MIR_ADD, e.r(rem), e.r(rem), e.i(1));
        e.e3(MIR_AND, e.r(rem), e.r(rem), e.i(HM));
        e.place(Lnd1);
        MIR_label_t Lnorm = e.lab();
        e.e3(MIR_EQ, e.r(e.t4), e.r(rem), e.r(divisor));
        e.br(MIR_BEQ, Lnorm, e.r(e.t4), e.i(0));
        e.e2(MIR_MOV, e.r(rem), e.i(0));
        e.e3(MIR_ADD, e.r(q), e.r(q), e.i(1));
        e.e3(MIR_AND, e.r(q), e.r(q), e.i(HM));
        e.stf_imm(e.L->f_pf, 0);
        e.stf_imm(e.L->f_zf, 1);
        e.stf_imm(e.L->f_sf, 0);
        e.place(Lnorm);
        MIR_label_t Lnd2 = e.lab();
        e.br(MIR_BEQ, Lnd2, e.r(e.oa), e.i(0));
        e.e2(MIR_MOV, e.r(e.t4), e.i(0));
        e.e3(MIR_SUB, e.r(rem), e.r(e.t4), e.r(rem));
        e.e3(MIR_AND, e.r(rem), e.r(rem), e.i(HM));
        e.place(Lnd2);
        MIR_label_t Lsame = e.lab();
        e.e3(MIR_XOR, e.r(e.t4), e.r(e.oa), e.r(e.ob));
        e.br(MIR_BEQ, Lsame, e.r(e.t4), e.i(0));
        e.e2(MIR_MOV, e.r(e.t4), e.i(0));
        e.e3(MIR_SUB, e.r(q), e.r(e.t4), e.r(q));
        e.e3(MIR_AND, e.r(q), e.r(q), e.i(HM));
        if constexpr (!cpu_traits<V>::isa686) {
            MIR_label_t Lqok = e.lab();
            e.e3(MIR_NE, e.r(e.t4), e.r(q), e.i(SBIT));
            e.br(MIR_BNE, Lqok, e.r(e.t4), e.i(0));
            e.e2(MIR_MOV, e.r(e.ores), e.i(0));
            e.place(Lqok);
        }
        e.place(Lsame);
        MIR_label_t Lfault = e.lab(), Ldone = e.lab();
        e.br(MIR_BNE, Lfault, e.r(e.ores), e.i(0));
        if (bits == 8) {
            e.e3(MIR_AND, e.r(e.t4), e.r(q), e.i(0xFF));
            e.e3(MIR_LSH, e.r(rem), e.r(rem), e.i(8));
            e.e3(MIR_OR, e.r(e.t4), e.r(e.t4), e.r(rem));
            e.set16(0, e.t4);
        } else {
            e.e2(MIR_MOV, e.r(e.ob), e.r(q));
            e.set16(0, e.ob);
            e.set16(2, rem);
        }
        e.jmp(Ldone);
        e.place(Lfault);
        {
            const typename ectx::noreturn_arm arm(e);
            e.stage_fault();
            e.e3(MIR_ADD, e.r(e.t5), e.r(e.veip), e.i(e.offs[k]));
            e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->eip, e.cpu), e.r(e.t5));
            e.call_rv0(reinterpret_cast<const void *>(&h_div_de), e.p_r0, e.t0);
            e.jmp(e.Lexit);
        }
        e.place(Ldone);
    }

    // BSF 0F BC / BSR 0F BD: ZF = src==0; on src==0 the destination is preserved.
    static void emit_bitscan(ectx &e, const cell_t &c, u32 op2, u32 bits) {
        const u8 regf = static_cast<u8>((c.modrm >> 3) & 7);
        MIR_reg_t src = e.t0;
        if (c.ea.is_reg) e.e2(MIR_MOV, e.r(src), e.r(e.GR(c.modrm & 7)));
        else { emit_ea(e, c); mem_read(e, ea_seg(c), e.tea, bits / 8, src, SK_CACHED); }
        e.e2(bits == 16 ? MIR_UEXT16 : MIR_UEXT32, e.r(src), e.r(src));
        e.e3(MIR_EQ, e.r(e.t3), e.r(src), e.i(0));
        e.stf(e.L->f_zf, e.t3);
        MIR_reg_t result = e.t2;
        e.e2(MIR_MOV, e.r(result), e.r(e.GR(regf)));
        MIR_label_t Lskip = e.lab(), Lfound = e.lab(), Lloop = e.lab();
        e.br(MIR_BEQ, Lskip, e.r(src), e.i(0));
        MIR_reg_t idx = e.t1;
        e.e2(MIR_MOV, e.r(idx), e.i(op2 == 0xBC ? 0 : static_cast<i64>(bits - 1)));
        e.place(Lloop);
        e.e3(MIR_URSH, e.r(e.t4), e.r(src), e.r(idx));
        e.e3(MIR_AND, e.r(e.t4), e.r(e.t4), e.i(1));
        e.br(MIR_BNE, Lfound, e.r(e.t4), e.i(0));
        e.e3(MIR_ADD, e.r(idx), e.r(idx), e.i(op2 == 0xBC ? 1 : -1));
        e.jmp(Lloop);
        e.place(Lfound);
        e.e2(MIR_MOV, e.r(result), e.r(idx));
        e.place(Lskip);
        if (bits == 32) e.set32(regf, result); else e.set16(regf, result);
    }

    // BSWAP r32 (0F C8-CF). Reverses byte order and changes no flags. o16: architecturally
    // undefined encoding.
    static void emit_bswap(ectx &e, u32 op2, bool osize32) {
        const u8 reg = static_cast<u8>(op2 & 7);
        if (!osize32) {
            e.e2(MIR_MOV, e.r(e.GR(reg)), e.i(0));
            return;
        }
        MIR_reg_t v = e.t0;
        e.e2(MIR_UEXT32, e.r(v), e.r(e.GR(reg)));
        e.e3(MIR_URSH, e.r(e.t1), e.r(v), e.i(24));
        e.e3(MIR_URSH, e.r(e.t2), e.r(v), e.i(8));
        e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(0xFF00));
        e.e3(MIR_OR, e.r(e.t1), e.r(e.t1), e.r(e.t2));
        e.e3(MIR_LSH, e.r(e.t2), e.r(v), e.i(8));
        e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(0xFF0000));
        e.e3(MIR_OR, e.r(e.t1), e.r(e.t1), e.r(e.t2));
        e.e3(MIR_LSH, e.r(e.t2), e.r(v), e.i(24));
        e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(0xFF000000ll));
        e.e3(MIR_OR, e.r(e.t1), e.r(e.t1), e.r(e.t2));
        e.set32(reg, e.t1);
    }

    // XADD 0F C0/C1: temp = dst + src, full ADD flags; the source register receives the OLD
    // destination, then the destination receives the sum, so XADD r,r naming the same register
    // twice lands the sum.
    static void emit_xadd(ectx &e, const cell_t &c, u32 bits) {
        const u8 regf = static_cast<u8>((c.modrm >> 3) & 7);
        const u8 rm = static_cast<u8>(c.modrm & 7);
        if (c.ea.is_reg) {
            load_reg_operand(e, rm, bits, e.oa);
            load_reg_operand(e, regf, bits, e.ob);
            e.alu(ALU_add, bits);
            store_reg_operand(e, regf, bits, e.oa);
            store_reg_operand(e, rm, bits, e.ores);
        } else {
            emit_ea(e, c);
            mem_rmw_resolve(e, ea_seg(c), e.tea, bits / 8, e.oa);
            e.e2(bits == 8 ? MIR_UEXT8 : bits == 16 ? MIR_UEXT16 : MIR_UEXT32, e.r(e.oa), e.r(e.oa));
            load_reg_operand(e, regf, bits, e.ob);
            e.alu(ALU_add, bits);
            store_reg_operand(e, regf, bits, e.oa);
            mem_rmw_commit(e, bits / 8, e.ores);
        }
    }

    // CMPXCHG 0F B0/B1: flags = CMP(acc, dst). On match dst <- src, acc kept; on mismatch dst is
    // rewritten unchanged and acc <- dst. When the r/m destination is the accumulator, a match
    // writes src into it. The destination is stored on both paths: locked bus cycle.
    static void emit_cmpxchg(ectx &e, const cell_t &c, u32 bits) {
        const u8 regf = static_cast<u8>((c.modrm >> 3) & 7);
        const u8 rm = static_cast<u8>(c.modrm & 7);
        const bool memf = !c.ea.is_reg;
        if (memf) { emit_ea(e, c); mem_rmw_resolve(e, ea_seg(c), e.tea, bits / 8, e.t0); }
        else load_reg_operand(e, rm, bits, e.t0);
        e.e2(bits == 8 ? MIR_UEXT8 : bits == 16 ? MIR_UEXT16 : MIR_UEXT32, e.r(e.t0), e.r(e.t0));
        load_reg_operand(e, 0, bits, e.oa);
        e.e2(MIR_MOV, e.r(e.ob), e.r(e.t0));
        e.alu_flags_read_here = true;
        e.alu(ALU_sub, bits);
        e.alu_flags_read_here = false;
        load_reg_operand(e, regf, bits, e.t1);
        e.ldf(e.L->f_zf, e.t2);
        e.e2(MIR_MOV, e.r(e.t3), e.r(e.t0));
        e.e2(MIR_MOV, e.r(e.t4), e.r(e.t0));
        MIR_label_t Lmatch = e.lab(), Ldone = e.lab();
        e.br(MIR_BNE, Lmatch, e.r(e.t2), e.i(0));
        e.jmp(Ldone);
        e.place(Lmatch);
        e.e2(MIR_MOV, e.r(e.t3), e.r(e.t1));
        e.e2(MIR_MOV, e.r(e.t4), e.r(e.oa));
        e.place(Ldone);
        store_reg_operand(e, 0, bits, e.t4);
        if (memf) mem_rmw_commit(e, bits / 8, e.t3);
        else store_reg_operand(e, rm, bits, e.t3);
    }

    // CMPXCHG8B m64, 0F C7 /1, non-LOCK: compare EDX:EAX with the 64-bit memory operand. On
    // match, store ECX:EBX and set ZF; on mismatch, load the operand into EDX:EAX and clear ZF.
    // Only ZF is touched.
    static void emit_cmpxchg8b(ectx &e, const cell_t &c) {
        const u32 seg = ea_seg(c);
        emit_ea(e, c);
        mem_rmw_resolve(e, seg, e.tea, 8, e.tcnt);
        e.e2(MIR_UEXT32, e.r(e.t2), e.r(e.GR(0))); // EAX
        e.e2(MIR_UEXT32, e.r(e.t3), e.r(e.GR(2))); // EDX
        e.e3(MIR_LSH, e.r(e.t3), e.r(e.t3), e.i(32));
        e.e3(MIR_OR, e.r(e.t2), e.r(e.t2), e.r(e.t3)); // EDX:EAX
        e.e3(MIR_EQ, e.r(e.t4), e.r(e.tcnt), e.r(e.t2));
        e.stf(e.L->f_zf, e.t4);
        MIR_label_t Lmis = e.lab(), Ldone = e.lab();
        e.br(MIR_BEQ, Lmis, e.r(e.t4), e.i(0));
        e.e2(MIR_UEXT32, e.r(e.ores), e.r(e.GR(3)));
        e.e2(MIR_UEXT32, e.r(e.t0), e.r(e.GR(1)));
        e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(32));
        e.e3(MIR_OR, e.r(e.ores), e.r(e.ores), e.r(e.t0));
        mem_rmw_commit(e, 8, e.ores);
        e.jmp(Ldone);
        e.place(Lmis);
        e.e2(MIR_UEXT32, e.r(e.t0), e.r(e.tcnt)); e.set32(0, e.t0); // EAX = lo
        e.e3(MIR_URSH, e.r(e.t0), e.r(e.tcnt), e.i(32)); e.set32(2, e.t0); // EDX = hi
        e.place(Ldone);
    }

    // SHLD 0F A4 imm8 / A5 CL, SHRD 0F AC imm8 / AD CL, osize32: count &= 0x1F. count==0 leaves
    // the destination and ALL flags untouched; CF is the last bit shifted out; OF is written only
    // when count==1, AF forced to 1, SF/ZF/PF from the result. Count zero exits before the
    // operand page access on older models; P6 probes write permission, matching physical x86.
    static void emit_dshift(ectx &e, const cell_t &c, u32 op2) {
        const bool left = (op2 == 0xA4 || op2 == 0xA5);
        const bool clform = (op2 == 0xA5 || op2 == 0xAD);
        const u8 regf = static_cast<u8>((c.modrm >> 3) & 7); // src
        const u8 rm = static_cast<u8>(c.modrm & 7); // dst
        const bool memf = !c.ea.is_reg;
#if defined(EMUSYNE_X64_PARA)
        constexpr bool probe_zero = C::traits::isa686;
#else
        constexpr bool probe_zero = false;
#endif
        if (!clform && (c.immediate0 & 0x1F) == 0) {
            if (memf) {
                emit_ea(e, c);
                if constexpr (probe_zero) mem_rmw_resolve(e, ea_seg(c), e.tea, 4, e.t0);
            }
            return;
        }
        MIR_label_t Lcount0{};
        if (clform) {
            e.e3(MIR_AND, e.r(e.tcnt), e.r(e.GR(1)), e.i(0x1F));
            e.pin(regf);
            if (memf) {
                emit_ea(e, c);
                if constexpr (probe_zero) mem_rmw_resolve(e, ea_seg(c), e.tea, 4, e.t0);
            } else e.pin(rm);
            Lcount0 = e.lab();
            e.br(MIR_BEQ, Lcount0, e.r(e.tcnt), e.i(0));
        } else {
            e.e2(MIR_MOV, e.r(e.tcnt), e.i(c.immediate0 & 0x1F));
        }
        if (memf) {
            if (!clform) emit_ea(e, c);
            if (!clform || !probe_zero) mem_rmw_resolve(e, ea_seg(c), e.tea, 4, e.t0);
        }
        else e.e2(MIR_MOV, e.r(e.t0), e.r(e.GR(rm)));
        e.e2(MIR_UEXT32, e.r(e.t0), e.r(e.t0));
        e.e2(MIR_UEXT32, e.r(e.t1), e.r(e.GR(regf)));
        e.e2(MIR_MOV, e.r(e.t2), e.i(32));
        e.e3(MIR_SUB, e.r(e.t2), e.r(e.t2), e.r(e.tcnt));
        if (left) {
            e.e3(MIR_LSH, e.r(e.t3), e.r(e.t0), e.r(e.tcnt));
            e.e3(MIR_URSH, e.r(e.t4), e.r(e.t1), e.r(e.t2));
            e.e3(MIR_OR, e.r(e.t3), e.r(e.t3), e.r(e.t4));
            e.e3(MIR_URSH, e.r(e.t5), e.r(e.t0), e.r(e.t2));
            e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.i(1));
        } else {
            e.e3(MIR_URSH, e.r(e.t3), e.r(e.t0), e.r(e.tcnt));
            e.e3(MIR_LSH, e.r(e.t4), e.r(e.t1), e.r(e.t2));
            e.e3(MIR_OR, e.r(e.t3), e.r(e.t3), e.r(e.t4));
            e.e3(MIR_SUB, e.r(e.t5), e.r(e.tcnt), e.i(1));
            e.e3(MIR_URSH, e.r(e.t5), e.r(e.t0), e.r(e.t5));
            e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.i(1));
        }
        e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(0xFFFFFFFFll));
        e.stf(e.L->f_cf, e.t5);
        e.e3(MIR_XOR, e.r(e.t4), e.r(e.t3), e.r(e.t0));
        e.e3(MIR_URSH, e.r(e.t4), e.r(e.t4), e.i(31));
        e.e3(MIR_AND, e.r(e.t4), e.r(e.t4), e.i(1));
        MIR_label_t Lskip_of = e.lab();
        e.br(MIR_BNE, Lskip_of, e.r(e.tcnt), e.i(1));
        e.stf(e.L->f_of, e.t4);
        e.place(Lskip_of);
        e.stf_imm(e.L->f_af, 1);
        e.szp(e.t3, 32);
        if (memf) mem_rmw_commit(e, 4, e.t3);
        else store_reg_operand(e, rm, 32, e.t3);
        if (clform) e.place(Lcount0);
    }

    // SHLD/SHRD osize16: count &= 0x1F, masked mod 32 even for the 16-bit form. count in 1..16
    // uses the concatenation SHLD dst:src / SHRD src:dst; count in 17..31 is undefined. count==0
    // leaves the destination and all flags untouched; OF only when count==1, AF=1, SF/ZF/PF from
    // the result.
    static void emit_dshift16(ectx &e, const cell_t &c, u32 op2) {
        const bool left = (op2 == 0xA4 || op2 == 0xA5);
        const bool clform = (op2 == 0xA5 || op2 == 0xAD);
        const u8 regf = static_cast<u8>((c.modrm >> 3) & 7); // src
        const u8 rm = static_cast<u8>(c.modrm & 7); // dst
        const bool memf = !c.ea.is_reg;
#if defined(EMUSYNE_X64_PARA)
        constexpr bool probe_zero = C::traits::isa686;
#else
        constexpr bool probe_zero = false;
#endif
        if (!clform && (c.immediate0 & 0x1F) == 0) {
            if (memf) {
                emit_ea(e, c);
                if constexpr (probe_zero) mem_rmw_resolve(e, ea_seg(c), e.tea, 2, e.t0);
            }
            return;
        }
        MIR_label_t Lcount0{};
        if (clform) {
            e.e3(MIR_AND, e.r(e.tcnt), e.r(e.GR(1)), e.i(0x1F));
            e.pin(regf);
            if (memf) {
                emit_ea(e, c);
                if constexpr (probe_zero) mem_rmw_resolve(e, ea_seg(c), e.tea, 2, e.t0);
            } else e.pin(rm);
            Lcount0 = e.lab();
            e.br(MIR_BEQ, Lcount0, e.r(e.tcnt), e.i(0));
        } else {
            e.e2(MIR_MOV, e.r(e.tcnt), e.i(c.immediate0 & 0x1F));
        }
        if (memf) {
            if (!clform) emit_ea(e, c);
            if (!clform || !probe_zero) mem_rmw_resolve(e, ea_seg(c), e.tea, 2, e.t0);
        }
        else e.e2(MIR_MOV, e.r(e.t0), e.r(e.GR(rm)));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(0xFFFF));
        e.e3(MIR_AND, e.r(e.t1), e.r(e.GR(regf)), e.i(0xFFFF));
        MIR_label_t Lhi = e.lab(), Lflags = e.lab();
        e.br(MIR_UBGT, Lhi, e.r(e.tcnt), e.i(16));
        if (left) {
            e.e3(MIR_LSH, e.r(e.t2), e.r(e.t0), e.i(16));
            e.e3(MIR_OR, e.r(e.t2), e.r(e.t2), e.r(e.t1));
            e.e2(MIR_MOV, e.r(e.t4), e.i(32));
            e.e3(MIR_SUB, e.r(e.t4), e.r(e.t4), e.r(e.tcnt));
            e.e3(MIR_URSH, e.r(e.t5), e.r(e.t2), e.r(e.t4));
            e.e3(MIR_LSH, e.r(e.t3), e.r(e.t2), e.r(e.tcnt));
            e.e3(MIR_URSH, e.r(e.t3), e.r(e.t3), e.i(16));
        } else {
            e.e3(MIR_LSH, e.r(e.t2), e.r(e.t1), e.i(16));
            e.e3(MIR_OR, e.r(e.t2), e.r(e.t2), e.r(e.t0));
            e.e3(MIR_SUB, e.r(e.t4), e.r(e.tcnt), e.i(1));
            e.e3(MIR_URSH, e.r(e.t5), e.r(e.t2), e.r(e.t4));
            e.e3(MIR_URSH, e.r(e.t3), e.r(e.t2), e.r(e.tcnt));
        }
        e.jmp(Lflags);
        e.place(Lhi);
        e.e3(MIR_SUB, e.r(e.oa), e.r(e.tcnt), e.i(16));
        if (left) {
            e.e3(MIR_LSH, e.r(e.t2), e.r(e.t1), e.i(16));
            // 386/P5: src:src. P6: src:dst, the low 32 bits of dst:src:dst.
            e.e3(MIR_OR, e.r(e.t2), e.r(e.t2),
                 e.r(C::traits::dshift16_p6_wrap ? e.t0 : e.t1));
            e.e2(MIR_MOV, e.r(e.t4), e.i(32));
            e.e3(MIR_SUB, e.r(e.t4), e.r(e.t4), e.r(e.oa));
            e.e3(MIR_URSH, e.r(e.t5), e.r(e.t2), e.r(e.t4));
            e.e3(MIR_LSH, e.r(e.t3), e.r(e.t2), e.r(e.oa));
            e.e3(MIR_URSH, e.r(e.t3), e.r(e.t3), e.i(16));
        } else {
            // 386/P5: src:src. P6: dst:src, the low 32 bits selected by dst:src:dst >> count.
            e.e3(MIR_LSH, e.r(e.t2),
                 e.r(C::traits::dshift16_p6_wrap ? e.t0 : e.t1), e.i(16));
            e.e3(MIR_OR, e.r(e.t2), e.r(e.t2), e.r(e.t1));
            e.e3(MIR_SUB, e.r(e.t4), e.r(e.oa), e.i(1));
            e.e3(MIR_URSH, e.r(e.t5), e.r(e.t2), e.r(e.t4));
            e.e3(MIR_URSH, e.r(e.t3), e.r(e.t2), e.r(e.oa));
        }
        e.place(Lflags);
        e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(0xFFFF));
        e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.i(1));
        e.stf(e.L->f_cf, e.t5);
        e.e3(MIR_XOR, e.r(e.t4), e.r(e.t3), e.r(e.t0));
        e.e3(MIR_URSH, e.r(e.t4), e.r(e.t4), e.i(15));
        e.e3(MIR_AND, e.r(e.t4), e.r(e.t4), e.i(1));
        MIR_label_t Lskip_of = e.lab();
        e.br(MIR_BNE, Lskip_of, e.r(e.tcnt), e.i(1));
        e.stf(e.L->f_of, e.t4);
        e.place(Lskip_of);
        e.stf_imm(e.L->f_af, 1);
        e.szp(e.t3, 16);
        if (memf) mem_rmw_commit(e, 2, e.t3);
        else store_reg_operand(e, rm, 16, e.t3);
        if (clform) e.place(Lcount0);
    }

    // BT/BTS/BTR/BTC: 0F A3/AB/B3/BB reg-source, 0F BA/4-7 imm8. The bit index is taken mod
    // operand-size; CF receives the selected bit, read before any modify. BT does not write the
    // operand; BTS/BTR/BTC write the modified value. A register bit offset on a memory operand is
    // a signed bit-string index: the element address moves by (offset SAR 5)*4, or
    // (offset SAR 4)*2 at 16 bits, wrapped to the address size.
    static void emit_bt(ectx &e, const cell_t &c, u32 op2, u32 bits) {
        const u32 btop = op2 == 0xBA ? static_cast<u32>(((c.modrm >> 3) & 7) - 4)
                       : op2 == 0xA3            ? 0u : op2 == 0xAB            ? 1u : op2 == 0xB3            ? 2u : 3u;
        const u8 rm = static_cast<u8>(c.modrm & 7);
        // The BA imm form's bit index is bounded < width, so its element sits at the EA.
        const bool memf = !c.ea.is_reg;
        MIR_reg_t v = e.t0;
        if (memf) {
            emit_ea(e, c);
            if (op2 != 0xBA) {
                const MIR_reg_t offset = e.GR(static_cast<u8>((c.modrm >> 3) & 7));
                e.e2(bits == 16 ? MIR_EXT16 : MIR_EXT32, e.r(e.t2), e.r(offset));
                e.e3(MIR_RSH, e.r(e.t2), e.r(e.t2), e.i(bits == 16 ? 4 : 5));
                e.e3(MIR_LSH, e.r(e.t2), e.r(e.t2), e.i(bits == 16 ? 1 : 2));
                e.e3(MIR_ADD, e.r(e.tea), e.r(e.tea), e.r(e.t2));
                if (c.ea.address32) e.e2(MIR_UEXT32, e.r(e.tea), e.r(e.tea));
                else e.e3(MIR_AND, e.r(e.tea), e.r(e.tea), e.i(0xFFFF));
            }
            if (btop == 0) mem_read(e, ea_seg(c), e.tea, bits / 8, v, SK_CACHED);
            else mem_rmw_resolve(e, ea_seg(c), e.tea, bits / 8, v);
            e.e2(bits == 16 ? MIR_UEXT16 : MIR_UEXT32, e.r(v), e.r(v));
        } else {
            load_reg_operand(e, rm, bits, v);
        }
        MIR_reg_t bit = e.t2;
        if (op2 == 0xBA) {
            e.e2(MIR_MOV, e.r(bit), e.i(c.immediate0 & (bits - 1)));
        } else {
            e.e2(MIR_MOV, e.r(bit), e.r(e.GR(static_cast<u8>((c.modrm >> 3) & 7))));
            e.e3(MIR_AND, e.r(bit), e.r(bit), e.i(bits - 1));
        }
        e.e3(MIR_URSH, e.r(e.t3), e.r(v), e.r(bit));
        e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(1));
        e.stf(e.L->f_cf, e.t3);
        if (btop != 0) { // BTS/BTR/BTC
            e.e2(MIR_MOV, e.r(e.t4), e.i(1));
            e.e3(MIR_LSH, e.r(e.t4), e.r(e.t4), e.r(bit));
            if (btop == 1) e.e3(MIR_OR, e.r(v), e.r(v), e.r(e.t4)); // BTS
            else if (btop == 2) { e.e3(MIR_XOR, e.r(e.t4), e.r(e.t4), e.i(-1));
                                  e.e3(MIR_AND, e.r(v), e.r(v), e.r(e.t4)); } // BTR
            else e.e3(MIR_XOR, e.r(v), e.r(v), e.r(e.t4)); // BTC
            if (memf) mem_rmw_commit(e, bits / 8, v);
            else store_reg_operand(e, rm, bits, v);
        }
    }

#include "opcodes_string.inc"

    // CPUID 0F A2: EAX==0 -> vendor "GenuineIntel". Reg indices: EAX=0, ECX=1, EDX=2, EBX=3.
    // INVD/WBINVD 0F 08/09: in protected mode CR0.PE at CPL != 0 it raises #GP.
    static void emit_invd(ectx &e) {
        if (e.cpl != 0) {
            MIR_label_t Lok = e.lab();
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_I32, e.L->cr0, e.cpu));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1));
            e.br(MIR_BEQ, Lok, e.r(e.t0), e.i(0));
            {
                const typename ectx::noreturn_arm arm(e);
                e.stage_fault();
                e.e3(MIR_ADD, e.r(e.t5), e.r(e.veip), e.i(e.offs[e.k]));
                e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->eip, e.cpu), e.r(e.t5));
                e.call_rv0(reinterpret_cast<const void *>(&h_gp13), e.p_r0, e.t0);
                e.jmp(e.Lexit);
            }
            e.place(Lok);
        }
    }

    // MOV r/m,Sreg 0x8C: reg dest with osize32 zero-extends to r32; otherwise a 16-bit write,
    // memory dest is always 16 bits.
    static void emit_mov_rm_seg(ectx &e, const cell_t &c) {
        const u8 srf = static_cast<u8>((c.modrm >> 3) & 7);
        const u8 rm = static_cast<u8>(c.modrm & 7);
        if (c.ea.is_reg) {
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U16, e.L->segsel[srf], e.cpu));
            if (c.osize32) e.set32(rm, e.t0); else e.set16(rm, e.t0);
        } else {
            emit_ea(e, c);
            e.e2(MIR_MOV, e.r(e.tval), e.m(MIR_T_U16, e.L->segsel[srf], e.cpu));
            mem_write(e, ea_seg(c), e.tea, 2, e.tval, SK_CACHED);
        }
    }

    // Descriptor tables are system operands.
    static void emit_system_desc_hit(ectx &e, MIR_reg_t linear, MIR_reg_t lo, MIR_reg_t hi,
                                     MIR_label_t Lslow) {
        const x86_mir_layout *L = e.L;
        e.e3(MIR_AND, e.r(e.t0), e.r(linear), e.i(0xFFF));
        e.br(MIR_UBGT, Lslow, e.r(e.t0), e.i(0xFF8));
        e.e3(MIR_URSH, e.r(e.t2), e.r(linear), e.i(12));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.t2), e.i(2047));
        if ((L->te_stride & (L->te_stride - 1)) == 0) {
            i64 sh = 0;
            while ((i64{1} << sh) != L->te_stride) sh++;
            e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(sh));
        } else {
            e.e2(MIR_MOV, e.r(e.t1), e.i(L->te_stride));
            e.e3(MIR_MUL, e.r(e.t0), e.r(e.t0), e.r(e.t1));
        }
        e.e2(MIR_MOV, e.r(e.t3),
             e.m(MIR_T_I64, L->native_pointer + NP_TLB * sizeof(void *), e.cpu));
        e.e3(MIR_ADD, e.r(e.t3), e.r(e.t3), e.r(e.t0));
        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U32, L->te_tag, e.t3));
        e.e3(MIR_ADD, e.r(e.t2), e.r(e.t2), e.i(1));
        e.br(MIR_BNE, Lslow, e.r(e.t0), e.r(e.t2));
        e.e2(MIR_MOV, e.r(e.rmwa), e.m(MIR_T_I64, L->te_host, e.t3));
        e.br(MIR_BEQ, Lslow, e.r(e.rmwa), e.i(0));
        e.e3(MIR_AND, e.r(e.t0), e.r(linear), e.i(0xFFF));
        e.e3(MIR_ADD, e.r(e.taddr), e.r(e.rmwa), e.r(e.t0));
        e.e2(MIR_MOV, e.r(lo), e.m(MIR_T_U32, 0, e.taddr));
        e.e2(MIR_MOV, e.r(hi), e.m(MIR_T_U32, 4, e.taddr));
    }

    // MOV Sreg,r/m: re-reading and fully qualifying the live descriptor is mandatory even when
    // the selector equals its current value: software may have changed the table entry or
    // cleared its Accessed bit.
    static void emit_mov_seg_rm(ectx &e, const cell_t &c) {
        const u32 seg = (c.modrm >> 3) & 7;
        const u32 rm = c.modrm & 7;
        MIR_label_t Lslow = e.lab(), Ltable_ldt = e.lab(), Ltable_ready = e.lab();
        MIR_label_t Ltype_ok = e.lab(), Lpriv_ok = e.lab(), Llimit_ready = e.lab();
        MIR_label_t Ldone = e.lab();

        e.req |= C::NSM_PROT_NOT_V86;

        if (c.ea.is_reg) {
            e.get16(rm, e.oa);
        } else {
            emit_ea(e, c);
            mem_read(e, ea_seg(c), e.tea, 2, e.oa, SK_CACHED);
        }

        // Null selectors have special data-segment semantics and SS rejects them.
        e.e3(MIR_AND, e.r(e.t0), e.r(e.oa), e.i(0xFFFC));
        e.br(MIR_BEQ, Lslow, e.r(e.t0), e.i(0));

        // Select GDT/LDT base and limit from TI.
        e.e3(MIR_AND, e.r(e.t0), e.r(e.oa), e.i(4));
        e.br(MIR_BNE, Ltable_ldt, e.r(e.t0), e.i(0));
        e.e2(MIR_MOV, e.r(e.taddr), e.m(MIR_T_U32, e.L->gdtr_base, e.cpu));
        e.e2(MIR_MOV, e.r(e.tval), e.m(MIR_T_U16, e.L->gdtr_limit, e.cpu));
        e.jmp(Ltable_ready);
        e.place(Ltable_ldt);
        e.e2(MIR_MOV, e.r(e.taddr), e.m(MIR_T_U32, e.L->ldtr_base, e.cpu));
        e.e2(MIR_MOV, e.r(e.tval), e.m(MIR_T_U32, e.L->ldtr_limit, e.cpu));
        e.place(Ltable_ready);
        e.e3(MIR_AND, e.r(e.t0), e.r(e.oa), e.i(0xFFF8));
        e.e3(MIR_ADD, e.r(e.t1), e.r(e.t0), e.i(7));
        e.br(MIR_UBGT, Lslow, e.r(e.t1), e.r(e.tval));
        e.e3(MIR_ADD, e.r(e.taddr), e.r(e.taddr), e.r(e.t0));
        e.e2(MIR_UEXT32, e.r(e.taddr), e.r(e.taddr));

        emit_system_desc_hit(e, e.taddr, e.ob, e.ores, Lslow);
        e.e3(MIR_URSH, e.r(e.tval), e.r(e.ores), e.i(8));
        e.e3(MIR_AND, e.r(e.tval), e.r(e.tval), e.i(0xFF)); // access byte

        // S must be one. MOV SS requires writable data at CPL; other data registers accept data
        // or readable code, with the ordinary conforming/nonconforming privilege distinction.
        e.e3(MIR_AND, e.r(e.t0), e.r(e.tval), e.i(0x10));
        e.br(MIR_BEQ, Lslow, e.r(e.t0), e.i(0));
        if (seg == SEG_SS) {
            e.e3(MIR_AND, e.r(e.t0), e.r(e.tval), e.i(0x08));
            e.br(MIR_BNE, Lslow, e.r(e.t0), e.i(0));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.tval), e.i(0x02));
            e.br(MIR_BEQ, Lslow, e.r(e.t0), e.i(0));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.oa), e.i(3));
            e.br(MIR_BNE, Lslow, e.r(e.t0), e.i(e.cpl));
            e.e3(MIR_URSH, e.r(e.t0), e.r(e.tval), e.i(5));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(3));
            e.br(MIR_BNE, Lslow, e.r(e.t0), e.i(e.cpl));
        } else {
            e.e3(MIR_AND, e.r(e.t0), e.r(e.tval), e.i(0x08));
            e.br(MIR_BEQ, Ltype_ok, e.r(e.t0), e.i(0)); // data
            e.e3(MIR_AND, e.r(e.t0), e.r(e.tval), e.i(0x02));
            e.br(MIR_BEQ, Lslow, e.r(e.t0), e.i(0)); // unreadable code
            e.place(Ltype_ok);
            e.e3(MIR_AND, e.r(e.t0), e.r(e.tval), e.i(0x0C));
            e.br(MIR_BEQ, Lpriv_ok, e.r(e.t0), e.i(0x0C)); // conforming code
            e.e3(MIR_URSH, e.r(e.t0), e.r(e.tval), e.i(5));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(3)); // DPL
            e.br(MIR_UBLT, Lslow, e.r(e.t0), e.i(e.cpl));
            e.e3(MIR_AND, e.r(e.t1), e.r(e.oa), e.i(3)); // RPL
            e.br(MIR_UBLT, Lslow, e.r(e.t0), e.r(e.t1));
            e.place(Lpriv_ok);
        }
        e.e3(MIR_AND, e.r(e.t0), e.r(e.tval), e.i(0x80));
        e.br(MIR_BEQ, Lslow, e.r(e.t0), e.i(0));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.tval), e.i(0x01));
        e.br(MIR_BEQ, Lslow, e.r(e.t0), e.i(0));
        if (seg == SEG_SS) {
            e.jmp(Lslow);
        }

        // Base = b2:b3:b4:b7.
        e.e3(MIR_URSH, e.r(e.t0), e.r(e.ob), e.i(16));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(0xFFFF));
        e.e3(MIR_AND, e.r(e.t1), e.r(e.ores), e.i(0xFF));
        e.e3(MIR_LSH, e.r(e.t1), e.r(e.t1), e.i(16));
        e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.r(e.t1));
        e.e3(MIR_AND, e.r(e.t1), e.r(e.ores), e.i(0xFF000000));
        e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.r(e.t1));
        e.e2(MIR_MOV, e.r(e.rmwa), e.r(e.t0));

        // Limit = b0:b1:(b6&0xf), expanded through G when present.
        e.e3(MIR_AND, e.r(e.t0), e.r(e.ob), e.i(0xFFFF));
        e.e3(MIR_URSH, e.r(e.t1), e.r(e.ores), e.i(16));
        e.e3(MIR_AND, e.r(e.t1), e.r(e.t1), e.i(0x0F));
        e.e3(MIR_LSH, e.r(e.t1), e.r(e.t1), e.i(16));
        e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.r(e.t1));
        e.e3(MIR_AND, e.r(e.t1), e.r(e.ores), e.i(1 << 23));
        e.br(MIR_BEQ, Llimit_ready, e.r(e.t1), e.i(0));
        e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(12));
        e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.i(0xFFF));
        e.place(Llimit_ready);
        e.e2(MIR_MOV, e.r(e.taddr), e.r(e.t0));

        e.e3(MIR_URSH, e.r(e.t2), e.r(e.ores), e.i(22));
        e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(1)); // D/B
        e.e3(MIR_URSH, e.r(e.t0), e.r(e.tval), e.i(3));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1));
        e.e3(MIR_XOR, e.r(e.t0), e.r(e.t0), e.i(1)); // data = !code
        e.e3(MIR_URSH, e.r(e.t3), e.r(e.tval), e.i(1));
        e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(1));
        e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.r(e.t0)); // writable data
        e.e3(MIR_URSH, e.r(e.t4), e.r(e.tval), e.i(2));
        e.e3(MIR_AND, e.r(e.t4), e.r(e.t4), e.i(1));
        e.e3(MIR_AND, e.r(e.t4), e.r(e.t4), e.r(e.t0)); // expand-down data

        e.e3(MIR_EQ, e.r(e.tval), e.r(e.rmwa), e.i(0));
        e.e3(MIR_EQ, e.r(e.t0), e.r(e.taddr), e.i(UINT32_MAX));
        e.e3(MIR_AND, e.r(e.tval), e.r(e.tval), e.r(e.t0));
        e.e3(MIR_XOR, e.r(e.t1), e.r(e.t4), e.i(1));
        e.e3(MIR_AND, e.r(e.tval), e.r(e.tval), e.r(e.t1));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.tval), e.r(e.t3));
        e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(1));
        e.e3(MIR_OR, e.r(e.tval), e.r(e.tval), e.r(e.t0));
        e.e3(MIR_EQ, e.r(e.t0), e.r(e.rmwa), e.i(0));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t4));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t2));
        e.e3(MIR_LSH, e.r(e.t1), e.r(e.t0), e.i(2));
        e.e3(MIR_OR, e.r(e.tval), e.r(e.tval), e.r(e.t1));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t3));
        e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(3));
        e.e3(MIR_OR, e.r(e.tval), e.r(e.tval), e.r(e.t0));
        e.e3(MIR_XOR, e.r(e.t0), e.r(e.t4), e.i(1));
        e.e3(MIR_LSH, e.r(e.t1), e.r(e.t0), e.i(4));
        e.e3(MIR_OR, e.r(e.tval), e.r(e.tval), e.r(e.t1));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t3));
        e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(5));
        e.e3(MIR_OR, e.r(e.tval), e.r(e.tval), e.r(e.t0));
        if (seg == SEG_SS) {
            e.e3(MIR_LSH, e.r(e.t0), e.r(e.t2), e.i(6));
            e.e3(MIR_OR, e.r(e.tval), e.r(e.tval), e.r(e.t0));
        }

        e.e2(MIR_MOV, e.r(e.ob), e.m(MIR_T_U8, e.sgd(seg, e.L->sg_flat), e.cpu));
        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.sgd(seg, e.L->sg_flatw), e.cpu));
        e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(1));
        e.e3(MIR_OR, e.r(e.ob), e.r(e.ob), e.r(e.t0));
        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.sgd(seg, e.L->sg_valid), e.cpu));
        e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_U8, e.sgd(seg, e.L->sg_ed), e.cpu));
        e.e3(MIR_AND, e.r(e.ores), e.r(e.t0), e.r(e.t1));
        e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_U32, e.sgd(seg, e.L->sg_base), e.cpu));
        e.e3(MIR_EQ, e.r(e.t1), e.r(e.t1), e.i(0));
        e.e3(MIR_AND, e.r(e.ores), e.r(e.ores), e.r(e.t1));
        e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_U8, e.sgd(seg, e.L->sg_db), e.cpu));
        e.e3(MIR_AND, e.r(e.ores), e.r(e.ores), e.r(e.t1));
        e.e3(MIR_LSH, e.r(e.t1), e.r(e.ores), e.i(2));
        e.e3(MIR_OR, e.r(e.ob), e.r(e.ob), e.r(e.t1));
        e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_U8, e.sgd(seg, e.L->sg_wr), e.cpu));
        e.e3(MIR_AND, e.r(e.ores), e.r(e.ores), e.r(e.t1));
        e.e3(MIR_LSH, e.r(e.ores), e.r(e.ores), e.i(3));
        e.e3(MIR_OR, e.r(e.ob), e.r(e.ob), e.r(e.ores));
        e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_U8, e.sgd(seg, e.L->sg_ed), e.cpu));
        e.e3(MIR_XOR, e.r(e.t1), e.r(e.t1), e.i(1));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t1));
        e.e3(MIR_LSH, e.r(e.ores), e.r(e.t0), e.i(4));
        e.e3(MIR_OR, e.r(e.ob), e.r(e.ob), e.r(e.ores));
        e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_U8, e.sgd(seg, e.L->sg_wr), e.cpu));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t1));
        e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(5));
        e.e3(MIR_OR, e.r(e.ob), e.r(e.ob), e.r(e.t0));
        if (seg == SEG_SS) {
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.sgd(seg, e.L->sg_db), e.cpu));
            e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(6));
            e.e3(MIR_OR, e.r(e.ob), e.r(e.ob), e.r(e.t0));
        }
        e.br(MIR_BNE, Lslow, e.r(e.ob), e.r(e.tval));

        e.e2(MIR_MOV, e.m(MIR_T_U32, e.sgd(seg, e.L->sg_base), e.cpu), e.r(e.rmwa));
        e.e2(MIR_MOV, e.m(MIR_T_U32, e.sgd(seg, e.L->sg_limit), e.cpu), e.r(e.taddr));
        e.e2(MIR_MOV, e.m(MIR_T_U8, e.sgd(seg, e.L->sg_db), e.cpu), e.r(e.t2));
        e.e2(MIR_MOV, e.m(MIR_T_U8, e.sgd(seg, e.L->sg_wr), e.cpu), e.r(e.t3));
        e.e2(MIR_MOV, e.m(MIR_T_U8, e.sgd(seg, e.L->sg_ed), e.cpu), e.r(e.t4));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.tval), e.i(1));
        e.e2(MIR_MOV, e.m(MIR_T_U8, e.sgd(seg, e.L->sg_flat), e.cpu), e.r(e.t0));
        e.e3(MIR_URSH, e.r(e.t0), e.r(e.tval), e.i(1));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1));
        e.e2(MIR_MOV, e.m(MIR_T_U8, e.sgd(seg, e.L->sg_flatw), e.cpu), e.r(e.t0));
        e.e2(MIR_MOV, e.r(e.t0), e.i(1));
        e.e2(MIR_MOV, e.m(MIR_T_U8, e.sgd(seg, e.L->sg_valid), e.cpu), e.r(e.t0));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.oa), e.i(3));
        e.e2(MIR_MOV, e.m(MIR_T_U8, e.sgd(seg, e.L->sg_pl), e.cpu), e.r(e.t0));
        e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->segsel[seg], e.cpu), e.r(e.oa));
        if (seg == SEG_SS) {
            e.e2(MIR_MOV, e.r(e.t0), e.i(1));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->interrupt_inhibit, e.cpu), e.r(e.t0));
        }
        e.jmp(Ldone);

        e.place(Lslow);
        e.stage_fault();
        e.call_rv2(reinterpret_cast<const void *>(&h_set_seg), e.p_r, e.t0,
                   e.i(seg), e.r(e.oa), true, true);
        e.finish_fault_helper();
        e.place(Ldone);
    }

    static void emit_cpuid(ectx &e) {
        const auto input = e.GR(0);
        MIR_label_t done = e.lab();
        constexpr u32 max = V == v80686_p3 ? 3 : 1;
        const auto edx = [&](u32 leaf, u32 features) {
            e.e2(MIR_MOV, e.r(e.t0), e.i(features));
            if constexpr (C::traits::isa686) {
                if (leaf == 1) {
                    e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_U32, e.L->apic_base, e.cpu));
                    e.e3(MIR_URSH, e.r(e.t1), e.r(e.t1), e.i(2));
                    e.e3(MIR_AND, e.r(e.t1), e.r(e.t1), e.i(1u << 9));
                    e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.r(e.t1));
                }
            }
            e.set32(2, e.t0);
        };
        for (u32 leaf = 0; leaf < max; ++leaf) {
            MIR_label_t next = e.lab();
            e.br(MIR_BNE, next, e.r(input), e.i(leaf));
            const auto v = cpuid_leaf<V>(leaf, e.st->xbox_cpuid);
            e.e2(MIR_MOV, e.r(e.t0), e.i(v.eax)); e.set32(0, e.t0);
            e.e2(MIR_MOV, e.r(e.t0), e.i(v.ebx)); e.set32(3, e.t0);
            e.e2(MIR_MOV, e.r(e.t0), e.i(v.ecx)); e.set32(1, e.t0);
            edx(leaf, v.edx);
            e.jmp(done); e.place(next);
        }
        constexpr auto v = cpuid_leaf<V>(max);
        e.e2(MIR_MOV, e.r(e.t0), e.i(v.eax)); e.set32(0, e.t0);
        e.e2(MIR_MOV, e.r(e.t0), e.i(v.ebx)); e.set32(3, e.t0);
        e.e2(MIR_MOV, e.r(e.t0), e.i(v.ecx)); e.set32(1, e.t0);
        edx(max, v.edx);
        e.place(done);
    }

#if defined(PC_CI_NATIVE_LINKED_CI_DIAG)
    static void emit_linked_ci_cell(ectx &e, native_block *nb) {
        e.stage_fault(true, false);
        e.e3(MIR_ADD, e.r(e.t5), e.r(e.veip), e.i(e.offs[e.k]));
        e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->eip, e.cpu), e.r(e.t5));
        e.gpr_full_helper_release();
        e.call_rv2(reinterpret_cast<const void *>(&h_exec_cell), e.p_r, e.t0,
                   e.i(reinterpret_cast<i64>(&nb->cells[e.k])), e.i(e.k), false, true);
        e.finish_fault_helper();
        e.reload_after_exec_cell();
        e.gpr_full_helper_acquire();
        e.fload_all();
        e.import_loaded_nzcv_to_pstate();
        MIR_label_t Lok = e.lab();
        e.br(MIR_BEQ, Lok, e.r(e.t0), e.i(0));
        e.x87_exit_top_fix();
        e.jmp(e.Lexit);
        e.place(Lok);
        if (e.k + 1 == e.ncells) {
#if X86_JIT_PC_RESIDENT
            e.e2(MIR_MOV, e.r(e.gpc), e.m(MIR_T_U32, e.L->eip, e.cpu));
#endif
            e.did_eip = true;
        }
    }
#endif

    static void mmx_load_bank(ectx &e, u32 index, MIR_reg_t dst) {
        auto &slot = e.mmx[index & 7];
        if (!slot.valid) {
            e.e2(MIR_DMOV, e.r(slot.v),
                 e.m(MIR_T_D, e.L->fmmx + static_cast<i64>(index & 7) * 8, e.cpu));
            slot.valid = true;
        }
        if (dst != slot.v) e.e2(MIR_DMOV, e.r(dst), e.r(slot.v));
    }

    static void mmx_store_bank(ectx &e, u32 index, MIR_reg_t src) {
#if X86_JIT_X64_PIN
        if (X87::core::host_simd_semantics(e.nb->snap_x87mode)) {
            // Only a written MMX destination acquires the all-ones exponent.
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu));
            e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.i(1u << (index & 7)));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu), e.r(e.t0));
        }
#endif
        auto &slot = e.mmx[index & 7];
        if (src != slot.v) e.e2(MIR_DMOV, e.r(slot.v), e.r(src));
        slot.valid = true;
        slot.dirty = true;
    }

    static void mmx_read_mem64(ectx &e, const cell_t &c, MIR_reg_t dst) {
        emit_ea(e, c);
        u32 width = 8;
#if X86_JIT_X64_PIN
        if (X87::core::host_simd_semantics(e.nb->snap_x87mode) && c.opcode2 >= 0x60 && c.opcode2 <= 0x62) width = 4;
#endif
        mem_read(e, ea_seg(c), e.tea, width, e.oa, SK_CACHED);
        e.e2(MIR_I2DB, e.r(dst), e.r(e.oa));
    }

    static void mmx_native_significand(ectx &e, u32 p, bool narrow) {
        const u32 fraction_bits = narrow ? 23 : 52;
        const u64 fraction_mask = (UINT64_C(1) << fraction_bits) - 1;
        const u64 exponent_mask = narrow ? 0x7f800000u : UINT64_C(0x7ff0000000000000);
        MIR_label_t Lspecial = e.lab(), Ldenormal = e.lab(), Lnormalize = e.lab(), Ldone = e.lab();
        e.e2(MIR_MOV, e.r(e.t1), e.m(narrow ? MIR_T_U32 : MIR_T_U64,
             (narrow ? e.L->fst_f : e.L->fst_d) + p * (narrow ? 4 : 8), e.cpu));
        e.e3(MIR_AND, e.r(e.t2), e.r(e.t1), e.i(static_cast<i64>(exponent_mask)));
        e.e3(MIR_AND, e.r(e.t1), e.r(e.t1), e.i(static_cast<i64>(fraction_mask)));
        e.e3(MIR_LSH, e.r(e.t1), e.r(e.t1), e.i(63 - fraction_bits));
        e.br(MIR_BEQ, Lspecial, e.r(e.t2), e.i(static_cast<i64>(exponent_mask)));
        e.br(MIR_BEQ, Ldenormal, e.r(e.t2), e.i(0));
        e.e3(MIR_OR, e.r(e.t1), e.r(e.t1), e.i(INT64_MIN));
        e.jmp(Ldone);
        e.place(Lspecial);
        // Signed infinity has only the integer bit.
        e.e3(MIR_NE, e.r(e.t1), e.r(e.t1), e.i(0));
        e.e3(MIR_LSH, e.r(e.t1), e.r(e.t1), e.i(62));
        e.e3(MIR_OR, e.r(e.t1), e.r(e.t1), e.i(INT64_MIN));
        e.jmp(Ldone);
        e.place(Ldenormal);
        e.br(MIR_BEQ, Ldone, e.r(e.t1), e.i(0));
        e.place(Lnormalize);
        e.e3(MIR_LSH, e.r(e.t1), e.r(e.t1), e.i(1));
        e.br(MIR_BGE, Lnormalize, e.r(e.t1), e.i(0));
        e.place(Ldone);
    }

    static void mmx_enter(ectx &e) {
        e.req |= C::NSM_FPU_OK | C::NSM_CS32;
        if (e.mmx_ready) return;
        MIR_label_t Lgraph_ready = e.region_mmx_ready != MIR_NON_VAR ? e.lab() : nullptr;
        if (Lgraph_ready)
            e.br(MIR_BNE, Lgraph_ready, e.r(e.region_mmx_ready), e.i(0));
        if (e.x87_inline) {
            e.x87_spill(false);
            for (auto &sl : e.xs) {
                sl.res = ectx::XS_UNKNOWN;
                sl.dirty = false;
            }
            e.vtop_valid = false;
            e.x87_last_opc = 0;
            e.x87_data_valid = false;
            e.x87_data_seg = -1;
        }
        MIR_label_t Lready = e.lab();
        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu));
        e.br(MIR_BEQ, Lready, e.r(e.t0), e.i(0xFF));
        if (Lgraph_ready) e.mmx_spill(true);
        for (u32 p = 0; p < 8; ++p) {
            MIR_label_t Lraw = e.lab();
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1u << p));
            e.br(MIR_BNE, Lraw, e.r(e.t0), e.i(0));
            if (e.nb->snap_x87mode == 2) {
                MIR_label_t Lwide = e.lab(), Lconverted = e.lab();
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fnative_precision, e.cpu));
                e.br(MIR_BNE, Lwide, e.r(e.t0), e.i(X87::core::NATIVE_FP32));
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
                e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1u << p));
                e.br(MIR_BNE, Lwide, e.r(e.t0), e.i(0));
                mmx_native_significand(e, p, true);
                e.jmp(Lconverted);
                e.place(Lwide);
                mmx_native_significand(e, p, false);
                e.place(Lconverted);
            } else {
                e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_U64,
                     e.L->fst_raw + p * sizeof(floatx80) + offsetof(floatx80, low), e.cpu));
            }
            e.e2(MIR_MOV, e.m(MIR_T_U64, e.L->fmmx + p * 8, e.cpu), e.r(e.t1));
            e.place(Lraw);
        }
        if (Lgraph_ready) e.region_mmx_load();
        e.place(Lready);
        e.e2(MIR_MOV, e.m(MIR_T_U64, e.L->ftag, e.cpu), e.i(0));
        e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->ftop, e.cpu), e.i(0));
#if X86_JIT_X64_PIN
        if (!X87::core::host_simd_semantics(e.nb->snap_x87mode))
#endif
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu), e.i(0xFF));
        e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fwide, e.cpu), e.i(0));
        e.e2(MIR_MOV, e.r(e.t4), e.m(MIR_T_I64, e.L->nsm, e.cpu));
        e.e3(MIR_AND, e.r(e.t4), e.r(e.t4), e.i(~static_cast<i64>(C::NSM_X87_NARROW)));
        e.e3(MIR_OR, e.r(e.t4), e.r(e.t4), e.i(C::NSM_X87_WIDE));
        e.e2(MIR_MOV, e.m(MIR_T_I64, e.L->nsm, e.cpu), e.r(e.t4));
        e.e2(MIR_MOV, e.r(e.gmask), e.r(e.t4));
        if (Lgraph_ready) {
            e.e2(MIR_MOV, e.r(e.region_mmx_ready), e.i(1));
            e.place(Lgraph_ready);
        }
        e.mmx_ready = true;
    }

    static void mmx_binary(ectx &e, const cell_t &c, MIR_insn_code_t code) {
        const u32 dst = (c.modrm >> 3) & 7, rm = c.modrm & 7;
        if (c.ea.is_reg) {
            mmx_enter(e);
            mmx_load_bank(e, rm, e.mmxb);
        } else {
            mmx_read_mem64(e, c, e.mmxb);
            mmx_enter(e);
        }
        mmx_load_bank(e, dst, e.mmxa);
        e.put(MIR_new_insn(e.mc, code, e.r(e.mmxr), e.r(e.mmxa), e.r(e.mmxb)));
        mmx_store_bank(e, dst, e.mmxr);
    }

    static void mmx_variable_shift(ectx &e, const cell_t &c, MIR_insn_code_t code,
                                   u32 width) {
        const u32 dst = (c.modrm >> 3) & 7, rm = c.modrm & 7;
        if (c.ea.is_reg) {
            mmx_enter(e);
            mmx_load_bank(e, rm, e.mmxb);
        } else {
            mmx_read_mem64(e, c, e.mmxb);
            mmx_enter(e);
        }
        // x86 uses the complete unsigned qword as its count and all values above the lane width
        // have one result.
        e.e2(MIR_D2IB, e.r(e.oa), e.r(e.mmxb));
        MIR_label_t Lok = e.lab();
        e.br(MIR_UBLE, Lok, e.r(e.oa), e.i(width));
        e.e2(MIR_MOV, e.r(e.oa), e.i(width));
        e.place(Lok);
        e.e2(MIR_I2DB, e.r(e.mmxb), e.r(e.oa));
        mmx_load_bank(e, dst, e.mmxa);
        e.put(MIR_new_insn(e.mc, code, e.r(e.mmxr), e.r(e.mmxa), e.r(e.mmxb)));
        mmx_store_bank(e, dst, e.mmxr);
    }

    // Snapshot a physical MMX payload without taking ownership. Faulting stores must leave
    // the prior x87 tags/TOP/ownership untouched until every selected destination is writable.
    static MIR_reg_t mmx_peek_bits(ectx &e, u32 index, const char *name) {
        const auto result = sse_reg(e, name);
        if (e.mmx_ready) {
            mmx_load_bank(e, index, e.mmxa);
            e.e2(MIR_D2IB, e.r(result), e.r(e.mmxa));
            return result;
        }
        if (e.x87_inline) e.x87_spill(false);
        e.mmx_spill(false);
        MIR_label_t raw = e.lab(), done = e.lab();
        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1u << index));
        e.br(MIR_BNE, raw, e.r(e.t0), e.i(0));
        if (e.nb->snap_x87mode == 2) {
            MIR_label_t wide = e.lab(), converted = e.lab();
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fnative_precision, e.cpu));
            e.br(MIR_BNE, wide, e.r(e.t0), e.i(X87::core::NATIVE_FP32));
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1u << index));
            e.br(MIR_BNE, wide, e.r(e.t0), e.i(0));
            mmx_native_significand(e, index, true); e.jmp(converted);
            e.place(wide); mmx_native_significand(e, index, false); e.place(converted);
            e.e2(MIR_MOV, e.r(result), e.r(e.t1));
        } else e.e2(MIR_MOV, e.r(result), e.m(MIR_T_U64,
            e.L->fst_raw + index * sizeof(floatx80) + offsetof(floatx80, low), e.cpu));
        e.jmp(done); e.place(raw);
        e.e2(MIR_MOV, e.r(result), e.m(MIR_T_U64, e.L->fmmx + index * 8, e.cpu));
        e.place(done); return result;
    }

    static void emit_mmx_direct(ectx &e, const cell_t &c) {
        const u8 op = c.opcode2;
        const u32 dst = (c.modrm >> 3) & 7, sub = dst, rm = c.modrm & 7;
        e.req |= C::NSM_FPU_OK | C::NSM_CS32;
        if (op == 0x77) { // EMMS: all x87 tags become empty.
            if (e.x87_inline) {
                e.x87_spill(false);
                for (auto &slot : e.xs) { slot.res = ectx::XS_UNKNOWN; slot.dirty = false; }
                e.x87_res_count = 0; e.xu = 0;
                e.xmeta_valid = e.xmeta_dirty = false;
                e.vtop_valid = false;
                e.x87_last_opc = 0;
                e.x87_data_valid = false; e.x87_data_seg = -1;
                e.x87_wide_compile_mask = 0; e.x87_wide_compile_unknown = false;
            }
            if (e.region_mmx_ready == MIR_NON_VAR) e.mmx_spill(false);
            else e.e2(MIR_MOV, e.r(e.region_mmx_ready), e.i(0));
            e.e2(MIR_MOV, e.m(MIR_T_U64, e.L->ftag, e.cpu),
                 e.i(INT64_C(0x0303030303030303)));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->ftop, e.cpu), e.i(0));
            e.vtop_valid = false;
            e.mmx_ready = false;
            return;
        }
        if (op == 0xc5 || op == 0xd7) {
            if (!c.ea.is_reg) { emit_indexed_ci_bail(e, e.nb, e.k); return; }
            mmx_enter(e); mmx_load_bank(e, rm, e.mmxa);
            e.e2(MIR_D2IB, e.r(e.oa), e.r(e.mmxa));
            if (op == 0xc5) {
                e.e3(MIR_URSH, e.r(e.ores), e.r(e.oa), e.i((c.immediate0 & 3) * 16));
                e.e2(MIR_UEXT16, e.r(e.ores), e.r(e.ores));
            } else {
                e.e2(MIR_MOV, e.r(e.ores), e.i(0));
                for (u32 n = 0; n < 8; ++n) {
                    e.e3(MIR_URSH, e.r(e.t0), e.r(e.oa), e.i(n * 7 + 7));
                    e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1u << n));
                    e.e3(MIR_OR, e.r(e.ores), e.r(e.ores), e.r(e.t0));
                }
            }
            e.set32(dst, e.ores); return;
        }
        if (op == 0xc4) {
            if (c.ea.is_reg) e.e2(MIR_UEXT16, e.r(e.ores), e.r(e.GR(rm)));
            else { emit_ea(e, c); mem_read(e, ea_seg(c), e.tea, 2, e.ores, SK_CACHED); }
            mmx_enter(e); mmx_load_bank(e, dst, e.mmxa);
            const u32 shift = (c.immediate0 & 3) * 16;
            e.e2(MIR_D2IB, e.r(e.oa), e.r(e.mmxa));
            e.e3(MIR_AND, e.r(e.oa), e.r(e.oa), e.i(static_cast<i64>(~(u64{0xffff} << shift))));
            e.e3(MIR_LSH, e.r(e.ores), e.r(e.ores), e.i(shift));
            e.e3(MIR_OR, e.r(e.ores), e.r(e.ores), e.r(e.oa));
            e.e2(MIR_I2DB, e.r(e.mmxr), e.r(e.ores)); mmx_store_bank(e, dst, e.mmxr); return;
        }
        if (op == 0x70) {
            if (c.ea.is_reg) { mmx_enter(e); mmx_load_bank(e, rm, e.mmxb); }
            else { mmx_read_mem64(e, c, e.mmxb); mmx_enter(e); }
            e.e2(MIR_D2IB, e.r(e.oa), e.r(e.mmxb));
            e.e2(MIR_MOV, e.r(e.ores), e.i(0));
            for (u32 n = 0; n < 4; ++n) {
                e.e3(MIR_URSH, e.r(e.t0), e.r(e.oa), e.i(((c.immediate0 >> (n * 2)) & 3) * 16));
                e.e2(MIR_UEXT16, e.r(e.t0), e.r(e.t0));
                e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(n * 16));
                e.e3(MIR_OR, e.r(e.ores), e.r(e.ores), e.r(e.t0));
            }
            e.e2(MIR_I2DB, e.r(e.mmxr), e.r(e.ores)); mmx_store_bank(e, dst, e.mmxr); return;
        }
        if (op == 0xe7) {
            if (c.ea.is_reg) { emit_indexed_ci_bail(e, e.nb, e.k); return; }
            const auto address = sse_address(e, c);
            mem_write_resolve(e, ea_seg(c), address, 8);
            mmx_enter(e); mmx_load_bank(e, dst, e.mmxa);
            e.e2(MIR_D2IB, e.r(e.ores), e.r(e.mmxa)); mem_write_commit(e, 8, e.ores);
            return;
        }
        if (op == 0xf7) {
            if (!c.ea.is_reg) { emit_indexed_ci_bail(e, e.nb, e.k); return; }
            const auto data = mmx_peek_bits(e, dst, "mask_data"), mask = mmx_peek_bits(e, rm, "mask_bits");
            const auto address = sse_reg(e, "mask_address"), value = sse_reg(e, "mask_byte");
            const u32 seg = c.seg_override < 0 ? SEG_DS : static_cast<u32>(c.seg_override);
            e.e2(c.asize32 ? MIR_UEXT32 : MIR_UEXT16, e.r(address), e.r(e.GR(7)));
#if defined(EMUSYNE_X64_PARA)
            // host MASKMOVQ: MMX state changes and the entire span is probed even when every
            // mask byte is zero.
            mmx_enter(e);
            mem_write_resolve(e, seg, address, 8);
#else
            for (u32 n = 0; n < 8; ++n) {
                MIR_label_t skip = e.lab();
                e.e3(MIR_AND, e.r(e.t0), e.r(mask), e.i(static_cast<i64>(u64{0x80} << (n * 8))));
                e.br(MIR_BEQ, skip, e.r(e.t0), e.i(0));
                e.e3(MIR_ADDS, e.r(e.tea), e.r(address), e.i(n));
                mem_write_resolve(e, seg, e.tea, 1); e.place(skip);
            }
#endif
            for (u32 n = 0; n < 8; ++n) {
                MIR_label_t skip = e.lab();
                e.e3(MIR_AND, e.r(e.t0), e.r(mask), e.i(static_cast<i64>(u64{0x80} << (n * 8))));
                e.br(MIR_BEQ, skip, e.r(e.t0), e.i(0));
                e.e3(MIR_URSH, e.r(value), e.r(data), e.i(n * 8));
                e.e3(MIR_ADDS, e.r(e.tea), e.r(address), e.i(n));
                mem_write(e, seg, e.tea, 1, value, SK_CACHED); e.place(skip);
            }
            mmx_enter(e); return;
        }
        if (op == 0x6E) { // MOVD mm,r/m32
            if (c.ea.is_reg) {
                e.e2(MIR_UEXT32, e.r(e.ores), e.r(e.GR(rm)));
            } else {
                emit_ea(e, c);
                mem_read(e, ea_seg(c), e.tea, 4, e.ores, SK_CACHED);
            }
            mmx_enter(e);
            e.e2(MIR_I2DB, e.r(e.mmxa), e.r(e.ores));
            mmx_store_bank(e, dst, e.mmxa);
            return;
        }
        if (op == 0x6F) { // MOVQ mm,mm/m64
            if (c.ea.is_reg) {
                mmx_enter(e);
                mmx_load_bank(e, rm, e.mmxa);
            } else {
                mmx_read_mem64(e, c, e.mmxa);
                mmx_enter(e);
            }
            mmx_store_bank(e, dst, e.mmxa);
            return;
        }
        if (op >= 0x71 && op <= 0x73) { // packed immediate shifts, MM register only
            const u32 count = c.immediate0 & 0xFFu;
            const u32 width = op == 0x71 ? 16u : op == 0x72 ? 32u : 64u;
            const u32 max = width - 1;
            mmx_enter(e);
            if (count == 0) return;
            mmx_load_bank(e, rm, e.mmxa);
            if (count > max && sub != 4) {
                e.e2(MIR_MOV, e.r(e.oa), e.i(0));
                e.e2(MIR_I2DB, e.r(e.mmxr), e.r(e.oa));
            } else {
                MIR_insn_code_t code = MIR_INSN_BOUND;
                if (op == 0x71)
                    code = sub == 2 ? MIR_MMX_PSRLW : sub == 4 ? MIR_MMX_PSRAW
                                                                  : MIR_MMX_PSLLW;
                else if (op == 0x72)
                    code = sub == 2 ? MIR_MMX_PSRLD : sub == 4 ? MIR_MMX_PSRAD
                                                                  : MIR_MMX_PSLLD;
                else
                    code = sub == 2 ? MIR_MMX_PSRLQ : MIR_MMX_PSLLQ;
                const u32 native_count = count > max ? max : count;
                e.put(MIR_new_insn(e.mc, code, e.r(e.mmxr), e.r(e.mmxa),
                                   e.i(native_count)));
            }
            mmx_store_bank(e, rm, e.mmxr);
            return;
        }
        if (op == 0x7E || op == 0x7F) { // MOVD/MOVQ r/m,mm
            const u32 size = op == 0x7E ? 4 : 8;
            if (!c.ea.is_reg) {
                emit_ea(e, c);
                mem_write_resolve(e, ea_seg(c), e.tea, size);
            }
            mmx_enter(e);
            mmx_load_bank(e, dst, e.mmxa);
            if (c.ea.is_reg) {
                if (size == 4) {
                    e.e2(MIR_D2IB, e.r(e.ores), e.r(e.mmxa));
                    e.set32(rm, e.ores);
                } else {
                    mmx_store_bank(e, rm, e.mmxa);
                }
            } else {
                e.e2(MIR_D2IB, e.r(e.ores), e.r(e.mmxa));
                mem_write_commit(e, size, e.ores);
            }
            return;
        }
        switch (op) {
            case 0xD1: mmx_variable_shift(e, c, MIR_MMX_VPSRLW, 16); return;
            case 0xE1: mmx_variable_shift(e, c, MIR_MMX_VPSRAW, 16); return;
            case 0xF1: mmx_variable_shift(e, c, MIR_MMX_VPSLLW, 16); return;
            case 0xD2: mmx_variable_shift(e, c, MIR_MMX_VPSRLD, 32); return;
            case 0xE2: mmx_variable_shift(e, c, MIR_MMX_VPSRAD, 32); return;
            case 0xF2: mmx_variable_shift(e, c, MIR_MMX_VPSLLD, 32); return;
            case 0xD3: mmx_variable_shift(e, c, MIR_MMX_VPSRLQ, 64); return;
            case 0xF3: mmx_variable_shift(e, c, MIR_MMX_VPSLLQ, 64); return;
            default: break;
        }
        MIR_insn_code_t code = MIR_INSN_BOUND;
        switch (op) {
            case 0x60: code = MIR_MMX_PUNPCKLBW; break;
            case 0x61: code = MIR_MMX_PUNPCKLWD; break;
            case 0x62: code = MIR_MMX_PUNPCKLDQ; break;
            case 0x63: code = MIR_MMX_PACKSSWB; break;
            case 0x64: code = MIR_MMX_PCMPGTB; break;
            case 0x65: code = MIR_MMX_PCMPGTW; break;
            case 0x66: code = MIR_MMX_PCMPGTD; break;
            case 0x67: code = MIR_MMX_PACKUSWB; break;
            case 0x68: code = MIR_MMX_PUNPCKHBW; break;
            case 0x69: code = MIR_MMX_PUNPCKHWD; break;
            case 0x6A: code = MIR_MMX_PUNPCKHDQ; break;
            case 0x6B: code = MIR_MMX_PACKSSDW; break;
            case 0x74: code = MIR_MMX_PCMPEQB; break;
            case 0x75: code = MIR_MMX_PCMPEQW; break;
            case 0x76: code = MIR_MMX_PCMPEQD; break;
            case 0xD5: code = MIR_MMX_PMULLW; break;
            case 0xD8: code = MIR_MMX_PSUBUSB; break;
            case 0xD9: code = MIR_MMX_PSUBUSW; break;
            case 0xDB: code = MIR_MMX_PAND; break;
            case 0xDC: code = MIR_MMX_PADDUSB; break;
            case 0xDD: code = MIR_MMX_PADDUSW; break;
            case 0xDF: code = MIR_MMX_PANDN; break;
            case 0xE5: code = MIR_MMX_PMULHW; break;
            case 0xE8: code = MIR_MMX_PSUBSB; break;
            case 0xE9: code = MIR_MMX_PSUBSW; break;
            case 0xEB: code = MIR_MMX_POR; break;
            case 0xEC: code = MIR_MMX_PADDSB; break;
            case 0xED: code = MIR_MMX_PADDSSW; break;
            case 0xEF: code = MIR_MMX_PXOR; break;
            case 0xF5: code = MIR_MMX_PMADDWD; break;
            case 0xF8: code = MIR_MMX_PSUBB; break;
            case 0xF9: code = MIR_MMX_PSUBW; break;
            case 0xFA: code = MIR_MMX_PSUBD; break;
            case 0xFC: code = MIR_MMX_PADDB; break;
            case 0xFD: code = MIR_MMX_PADDW; break;
            case 0xFE: code = MIR_MMX_PADDD; break;
            case 0xDA: code = MIR_MMX_PMINUB; break;
            case 0xDE: code = MIR_MMX_PMAXUB; break;
            case 0xE0: code = MIR_MMX_PAVGB; break;
            case 0xE3: code = MIR_MMX_PAVGW; break;
            case 0xE4: code = MIR_MMX_PMULHUW; break;
            case 0xEA: code = MIR_MMX_PMINSW; break;
            case 0xEE: code = MIR_MMX_PMAXSW; break;
            case 0xF6: code = MIR_MMX_PSADBW; break;
            default: break;
        }
        if (code == MIR_INSN_BOUND) abort();
        mmx_binary(e, c, code);
    }

#include "opcodes_sse.inc"

    static void emit_cell_production(ectx &e, native_block *nb) {
        const cell_t &c = e.cell();
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (e.lockstep_block) {
            e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U32, e.L->ccret, e.cpu));
            e.e3(MIR_SUB, e.r(e.t5), e.r(e.t5),
                 e.m(MIR_T_U32, e.L->lockstep_retired_base, e.cpu));
            if (e.k) e.e3(MIR_ADD, e.r(e.t5), e.r(e.t5), e.i(e.k));
            e.e2(MIR_MOV, e.m(MIR_T_U32, e.L->lockstep_retired_hint, e.cpu), e.r(e.t5));
        }
#endif
        const u8 op = c.opcode;
        const u8 sub = static_cast<u8>((c.modrm >> 3) & 7);
        const u8 regf = sub;
        const u8 rm = c.modrm & 7;
        const bool w32 = c.osize32;

        const u64 family = classify(c);
        if (op == 0x0F && c.opcode2 == 0xFF &&
            (c.immediate0 & C::decoded_native_hypercall_service)) {
            e.stage_fault(true);
            e.e3(MIR_ADD, e.r(e.t5), e.r(e.veip), e.i(e.next_offset()));
            e.e2(MIR_MOV, e.m(MIR_T_U32, e.L->eip, e.cpu), e.r(e.t5));
            e.gpr_full_helper_release();
            e.call_v1(reinterpret_cast<const void *>(&h_hypercall), e.p_c1,
                       e.i(static_cast<u8>(c.immediate0)), false, true);
            e.finish_fault_helper();
            e.reload_after_exec_cell();
            e.gpr_full_helper_acquire();
            e.fload_all();
            e.import_loaded_nzcv_to_pstate();
            e.x87_host_control_clean = false;
            e.mmx_ready = false;
            return;
        }
        if (op == 0x0F && c.opcode2 == 0xFF &&
            (c.immediate0 & (C::decoded_native_hypercall_interior |
                             C::decoded_native_hypercall_terminal)) &&
            emit_native_hypercall(e, nb, c))
            return;
        if (op == 0xCF && e.k + 1 == e.ncells && !nb->region) {
            emit_iret(e, nb, c);
            return;
        }
        if (wait_inline_eligible(c)) {
            MIR_label_t Lcontinue = e.lab();
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U16, e.L->fsw, e.cpu));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(X87::SW_ES));
            e.br(MIR_BEQ, Lcontinue, e.r(e.t0), e.i(0));
            emit_x87_ci_bail(e, nb);
            e.place(Lcontinue);
            return;
        }
        if (flagop_inline_eligible(c, e.cpl)) {
            switch (op) {
                case 0x9E: { // SAHF: AH -> SF/ZF/AF/PF/CF; OF and control flags untouched
                    e.get8(4, e.tval);
                    const auto from_ah = [&](i64 offset, u32 bit, bool invert = false) {
                        e.e3(MIR_URSH, e.r(e.t0), e.r(e.tval), e.i(bit));
                        e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1));
                        if (invert) e.e3(MIR_XOR, e.r(e.t0), e.r(e.t0), e.i(1));
                        e.stf(offset, e.t0);
                    };
                    from_ah(e.L->f_cf, 0);
                    from_ah(e.L->f_pf, 2, true);
                    from_ah(e.L->f_af, 4);
                    from_ah(e.L->f_zf, 6);
                    from_ah(e.L->f_sf, 7);
                    break;
                }
                case 0x9F: { // LAHF: SF/ZF/AF/PF/CF -> AH, with bit 1 fixed high
                    e.e2(MIR_MOV, e.r(e.tval), e.i(2));
                    const auto add = [&](i64 offset, u32 bit) {
                        e.ldf_bit(offset, e.t0);
                        if (bit) e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(bit));
                        e.e3(MIR_OR, e.r(e.tval), e.r(e.tval), e.r(e.t0));
                    };
                    add(e.L->f_cf, 0);
                    add(e.L->f_pf, 2);
                    add(e.L->f_af, 4);
                    add(e.L->f_zf, 6);
                    add(e.L->f_sf, 7);
                    e.set8(4, e.tval);
                    break;
                }
                case 0xF5:
                    e.ldf(e.L->f_cf, e.t0);
                    e.e3(MIR_XOR, e.r(e.t0), e.r(e.t0), e.i(1));
                    e.stf(e.L->f_cf, e.t0);
                    break;
                case 0xF8: e.stf_imm(e.L->f_cf, 0); break;
                case 0xF9: e.stf_imm(e.L->f_cf, 1); break;
                case 0xFA:
                    e.e2(MIR_MOV, e.r(e.t5), e.i(0));
                    e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->f_if, e.cpu), e.r(e.t5));
                    break;
                case 0xFB:
                    e.req |= C::NSM_IOPL_OK;
                    e.e2(MIR_MOV, e.r(e.t5), e.i(1));
                    e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->f_if, e.cpu), e.r(e.t5));
                    e.e2(MIR_MOV,
                         e.m(MIR_T_U8, e.L->interrupt_inhibit, e.cpu), e.r(e.t5));
                    break;
                case 0xFC: e.stf_imm(e.L->f_df, 0); break;
                case 0xFD: e.stf_imm(e.L->f_df, 1); break;
                default: break;
            }
            return;
        }
        if (pusha_popa_inline_eligible(c)) {
            emit_pusha_popa(e, c);
            return;
        }
        if (family == XNF_P6SIMD) {
            e.st->p6simd_cells.fetch_add(1, std::memory_order_relaxed);
            e.st->p6_helper_cells.fetch_add(1, std::memory_order_relaxed);
            e.mmx_spill(false);
            if (e.x87_inline) {
                e.x87_spill(false);
                for (auto &sl : e.xs) { sl.res = ectx::XS_UNKNOWN; sl.dirty = false; }
                e.vtop_valid = false;
                e.x87_last_opc = 0;
                e.x87_data_valid = false;
                e.x87_data_seg = -1;
                // Ordinary MMX/SSE operations do not change the x87 control word; FXRSTOR can
                // replace x87 CW.
                e.x87_wide_compile_unknown = true;
                const u8 p6rf = static_cast<u8>((c.modrm >> 3) & 7);
                if (c.opcode == 0x0F && c.opcode2 == 0xAE && !c.ea.is_reg && p6rf == 1)
                    e.x87_cw_dirty = true;
            }
            e.stage_fault(true, false);
            e.e3(MIR_ADD, e.r(e.t5), e.r(e.veip), e.i(e.offs[e.k]));
            e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->eip, e.cpu), e.r(e.t5));
            e.gpr_full_helper_release();
            e.call_rv2(reinterpret_cast<const void *>(&h_exec_cell), e.p_r, e.t0,
                       e.i(reinterpret_cast<i64>(&nb->cells[e.k])), e.i(e.k), false, true);
            e.finish_fault_helper();
            e.reload_after_exec_cell();
            e.gpr_full_helper_acquire();
            e.fload_all();
            e.import_loaded_nzcv_to_pstate();
            e.mmx_ready = false;
            MIR_label_t Lok = e.lab();
            e.br(MIR_BEQ, Lok, e.r(e.t0), e.i(0));
            e.x87_exit_top_fix();
            e.jmp(e.Lexit);
            e.place(Lok);
            if (e.k + 1 == e.ncells) {
#if X86_JIT_PC_RESIDENT
                e.e2(MIR_MOV, e.r(e.gpc), e.m(MIR_T_U32, e.L->eip, e.cpu));
#endif
                e.did_eip = true;
            }
            return;
        }
        if (family == XNF_SSE) {
            e.st->p6simd_cells.fetch_add(1, std::memory_order_relaxed);
            if (c.opcode2 == 0xae && ((c.modrm >> 3) & 7) <= 1) emit_fxstate(e, c);
#if defined(__aarch64__)
            else if (emit_sse_v128(e, c)) { }
#endif
            else if (direct_sse_fp_0f(c.opcode2)) emit_sse_fp(e, c);
            else emit_sse_moves(e, c);
            return;
        }
        if (family == XNF_MMX) {
            e.st->p6simd_cells.fetch_add(1, std::memory_order_relaxed);
            emit_mmx_direct(e, c);
            return;
        }
        if (family == XNF_CMOV)
            e.st->p6simd_cells.fetch_add(1, std::memory_order_relaxed);

        if (family == 0) {
            const bool is_x87 = op >= 0xD8 && op <= 0xDF;
            // Nonwaiting status/control reads consume no FP/MMX payload.
            if (x87_status_inline_eligible(c) && emit_x87_fast(e, nb)) return;
            bool narrow_wide_seam = false;
#ifdef PC_CI_NATIVE_CCALL_PROFILE
            if (is_x87)
                e.x87_fast_fallback_reason = e.x87_inline ? XFR_NONE : XFR_BLOCK_NOT_INLINE;
#endif
            if (is_x87 && e.x87_inline) {
                if (e.region_x87) {
                    const u32 ik = x87_inline_kind(c);
                    if (e.region_x87_dual) {
                        if (!emit_region_x87_dual(e, nb, ik)) emit_x87_ci_bail(e, nb);
                        return;
                    }
                    const bool needs_wide_bank = !e.x87_double &&
                        e.st->x87precision == X87::core::NATIVE_MIXED &&
                        (ik == XI_FLD64 || ik == XI_FILD32 || ik == XI_FILD64);
                    if (needs_wide_bank) {
                        emit_x87_ci_bail(e, nb);
                        return;
                    }
                    if (ik && emit_x87_inline(e, nb, ik)) {
                        e.st->x87inline_cells.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }
                    emit_x87_ci_bail(e, nb);
                    return;
                }
                // MMX and x87 share physical R0-R7.
                e.mmx_spill(false);
                e.mmx_ready = false;
#ifdef PC_CI_NATIVE_CCALL_PROFILE
                e.x87_fast_fallback_reason = e.x87_cw_dirty ? XFR_CW_DIRTY : XFR_NONE;
#endif
                const bool forced_fp32_wide =
                    e.st->x87precision == X87::core::NATIVE_FP32 &&
                    creates_x87_wide(c);
                const u8 wide_rf = static_cast<u8>((c.modrm >> 3) & 7);
                const bool mixed_fp32_wide_load =
                    e.st->x87precision == X87::core::NATIVE_MIXED && !e.x87_double &&
                    !c.ea.is_reg &&
                    ((c.opcode == 0xDD && wide_rf == 0) || // FLD m64real
                     (c.opcode == 0xDB && wide_rf == 0) || // FILD m32int
                     (c.opcode == 0xDF && wide_rf == 5)); // FILD m64int
                const bool forced_fp32_direct_seam =
                    e.st->x87precision == X87::core::NATIVE_FP32 && !e.x87_double &&
                    c.ea.is_reg && c.opcode == 0xD9 &&
                    (c.modrm == 0xD0 || (c.modrm >= 0xE8 && c.modrm <= 0xEE));
                narrow_wide_seam = !e.x87_double &&
                    (e.x87_wide_compile_unknown || e.x87_wide_compile_mask ||
                     forced_fp32_wide || mixed_fp32_wide_load || forced_fp32_direct_seam);
                if (!e.x87_cw_dirty && narrow_wide_seam &&
                    !e.x87_wide_compile_unknown &&
                    emit_x87_known_wide_resident(e, nb, e.x87_wide_compile_mask)) {
                    track_x87_wide_helper(c, e.x87_wide_compile_mask,
                                          e.x87_wide_compile_unknown, true);
                    e.st->x87inline_cells.fetch_add(1, std::memory_order_relaxed);
                    e.mmx_ready = false;
                    return;
                }
                if (!e.x87_cw_dirty && !narrow_wide_seam
                ) {
                    const u32 ik = x87_inline_kind(c);
#ifdef PC_CI_NATIVE_CCALL_PROFILE
                    e.x87_fast_fallback_reason = ik ? XFR_INLINE_REJECTED
                                                    : XFR_KIND_UNSUPPORTED;
#endif
                    if (ik && emit_x87_inline(e, nb, ik)) {
                        e.st->x87inline_cells.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }
                }
                e.mmx_spill(false);
                e.mmx_ready = false;
                e.x87_spill(false);
                for (auto &sl : e.xs) {
                    sl.res = ectx::XS_UNKNOWN;
                    sl.dirty = false;
                }
                e.vtop_valid = false;
                e.x87_last_opc = 0;
                e.x87_data_valid = false;
                e.x87_data_seg = -1;
                // CW writers (FLDCW/FLDENV/FRSTOR/FNINIT/FNSTENV, mem forms + DB E3) end
                // inline eligibility for the rest of the block: the entry class no longer
                // describes the live CW, and inline float compute would diverge from the
                // CI's per-CW arithmetic (the _ftol lesson, per-cell form).
                const u8 crf = static_cast<u8>((c.modrm >> 3) & 7);
                const bool cmem = (c.modrm >> 6) != 3;
                const bool fldcw = op == 0xD9 && cmem && crf == 5;
                if ((op == 0xD9 && cmem && (crf == 4 || crf == 6)) ||
                    (op == 0xDD && cmem && (crf == 4 || crf == 6)) ||
                    (op == 0xDB && c.modrm == 0xE3)
#if !defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                    || fldcw
#endif
                    )
                    e.x87_cw_dirty = true;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
#endif
            }
            if (is_x87 && !e.x87_inline) {
                // MMX and x87 alias the same physical payloads.
                e.mmx_spill(false);
                e.mmx_ready = false;
            }
            if (narrow_wide_seam) {
                if (emit_x87_wide_native(e, nb, e.x87_wide_compile_mask,
                                         e.x87_wide_compile_unknown)) {
                    track_x87_wide_helper(c, e.x87_wide_compile_mask,
                                          e.x87_wide_compile_unknown, true);
                    e.st->x87inline_cells.fetch_add(1, std::memory_order_relaxed);
                    e.mmx_ready = false;
                    return;
                }
#ifdef PC_CI_NATIVE_CCALL_PROFILE
                e.x87_fast_fallback_reason = e.x87_cw_dirty ? XFR_CW_DIRTY
                    : e.x87_wide_compile_unknown            ? XFR_WIDE_UNKNOWN
                    : e.x87_wide_compile_mask               ? XFR_WIDE_KNOWN : XFR_WIDE_DIRECT;
#endif
            }
            if (emit_x87_fast(e, nb)) {
                if (is_x87 && !e.x87_double)
                    track_x87_wide_helper(c, e.x87_wide_compile_mask,
                                          e.x87_wide_compile_unknown,
                                          e.st->x87precision == X87::core::NATIVE_FP32);
                e.mmx_ready = false;
                return;
            }
            e.stage_fault(true, false);
            e.e3(MIR_ADD, e.r(e.t5), e.r(e.veip), e.i(e.offs[e.k]));
            e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->eip, e.cpu), e.r(e.t5));
            e.gpr_full_helper_release();
            e.call_rv2(reinterpret_cast<const void *>(&h_exec_cell), e.p_r, e.t0,
                       e.i(reinterpret_cast<i64>(&nb->cells[e.k])), e.i(e.k), false, true);
            if (is_x87 && e.st->x87precision == X87::core::NATIVE_FP32)
                track_x87_wide_helper(c, e.x87_wide_compile_mask,
                                      e.x87_wide_compile_unknown, true);
            e.x87_host_control_clean = false;
            e.finish_fault_helper();
            e.reload_after_exec_cell();
            e.gpr_full_helper_acquire();
            e.fload_all();
            e.import_loaded_nzcv_to_pstate();
            e.mmx_ready = false;
            MIR_label_t Lok = e.lab();
            e.br(MIR_BEQ, Lok, e.r(e.t0), e.i(0));
            e.x87_exit_top_fix();
            e.jmp(e.Lexit);
            e.place(Lok);
            if (e.k + 1 == e.ncells) {
#if X86_JIT_PC_RESIDENT
                e.e2(MIR_MOV, e.r(e.gpc), e.m(MIR_T_U32, e.L->eip, e.cpu));
#endif
                e.did_eip = true;
            }
            e.st->ccall_cells.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        // Count and pointer updates preserve the high halves in the 16-bit form.
        if ((op >= 0xA4 && op <= 0xA7) || (op >= 0xAA && op <= 0xAF)) {
            if (c.rep) emit_string_rep(e, c, op);
            else emit_string_norep(e, c, op);
            e.st->string_native_cells.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        switch (op) {
            // ---- ASCII/decimal adjust and table lookup -------------------------------------
            case 0xD4: { // AAM imm8
                const u32 divisor = static_cast<u8>(c.immediate0);
                e.get8(0, e.oa);
                if (!divisor) {
                    // #DE with AX and the pre-instruction flags intact.
                    {
                        const typename ectx::noreturn_arm arm(e);
                        e.stage_fault();
                        e.e3(MIR_ADD, e.r(e.t5), e.r(e.veip), e.i(e.offs[e.k]));
                        e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->eip, e.cpu), e.r(e.t5));
                        e.call_rv0(reinterpret_cast<const void *>(&h_div_de), e.p_r0, e.t0);
                        e.jmp(e.Lexit);
                    }
                    return;
                }
                e.e2(MIR_MOV, e.r(e.t0), e.i(divisor));
                e.e3(MIR_UDIV, e.r(e.t1), e.r(e.oa), e.r(e.t0));
                e.e3(MIR_UMOD, e.r(e.t2), e.r(e.oa), e.r(e.t0));
                e.e3(MIR_LSH, e.r(e.t3), e.r(e.t1), e.i(8));
                e.e3(MIR_OR, e.r(e.t3), e.r(e.t3), e.r(e.t2));
                e.set16(0, e.t3);
                e.szp(e.t2, 8);
                e.stf_imm(e.L->f_cf, 0);
                e.stf_imm(e.L->f_of, 0);
                e.stf_imm(e.L->f_af, 0);
                return;
            }
            case 0xD5: { // AAD imm8: real internal byte ADD, then OF mirrors CF
                e.get8(0, e.oa);
                e.get8(4, e.ob);
                e.e3(MIR_MUL, e.r(e.ob), e.r(e.ob),
                     e.i(static_cast<u8>(c.immediate0)));
                e.e3(MIR_AND, e.r(e.ob), e.r(e.ob), e.i(0xff));
                e.alu_flags_read_here = true;
                e.alu(ALU_add, 8);
                e.alu_flags_read_here = false;
                e.set16(0, e.ores); // AL=result, AH=0
                e.ldf(e.L->f_cf, e.t0);
                e.stf(e.L->f_of, e.t0);
                return;
            }
            case 0xD6: { // SALC: AL = CF ? 0xff : 0; flags unchanged
                e.ldf(e.L->f_cf, e.t0);
                e.e3(MIR_SUB, e.r(e.t0), e.i(0), e.r(e.t0));
                e.set8(0, e.t0);
                return;
            }
            case 0xD7: { // XLAT: AL = byte ptr [selected-segment:EBX+AL]
                const u32 segment = c.seg_override < 0
                    ? static_cast<u32>(SEG_DS)
                    : static_cast<u32>(c.seg_override);
                e.get8(0, e.t0);
                e.e3(MIR_ADDS, e.r(e.tea), e.r(e.GR(3)), e.r(e.t0));
                if (!c.asize32)
                    e.e2(MIR_UEXT16, e.r(e.tea), e.r(e.tea));
                mem_read(e, segment, e.tea, 1, e.ores, SK_CACHED);
                e.set8(0, e.ores);
                return;
            }
            // ---- MOV -----------------------------------------------------------------------
            case 0x8C: emit_mov_rm_seg(e, c); return; // MOV r/m,Sreg
            case 0x8E: emit_mov_seg_rm(e, c); return; // MOV Sreg,r/m
            case 0x88: case 0x89: case 0x8A: case 0x8B: {
                const u32 bits = (op & 1) ? (w32 ? 32 : 16) : 8;
                const bool to_rm = (op & 2) == 0;
                if (c.ea.is_reg) {
                    load_reg_operand(e, to_rm ? regf : rm, bits, e.ores);
                    if (bits == 32) e.set32_sx(to_rm ? rm : regf, e.ores);
                    else store_reg_operand(e, to_rm ? rm : regf, bits, e.ores);
                } else {
                    const u32 seg = ea_seg(c);
                    emit_ea(e, c);
                    if (to_rm) {
                        load_reg_operand(e, regf, bits, e.ores);
                        mem_write(e, seg, e.tea, bits / 8, e.ores, SK_CACHED);
                    } else if (bits == 32) {
                        mem_read(e, seg, e.tea, 4, e.ores, SK_CACHED, false, true);
                        e.set32_sx(regf, e.ores);
                    } else {
                        mem_read(e, seg, e.tea, bits / 8, e.ores, SK_CACHED);
                        store_reg_operand(e, regf, bits, e.ores);
                    }
                }
                return;
            }
            case 0xB0: case 0xB1: case 0xB2: case 0xB3:
            case 0xB4: case 0xB5: case 0xB6: case 0xB7:
            case 0xB8: case 0xB9: case 0xBA: case 0xBB:
            case 0xBC: case 0xBD: case 0xBE: case 0xBF: {
                const u32 bits = (op & 8) ? (w32 ? 32 : 16) : 8;
                e.e2(MIR_MOV, e.r(e.ores),
                     e.i(bits == 32 ? static_cast<i64>(static_cast<i32>(c.immediate0))
                                    : static_cast<i64>(c.immediate0 & (bits == 16 ? 0xFFFFu : 0xFFu))));
                store_reg_operand(e, op & 7, bits, e.ores);
                return;
            }
            case 0xC6: case 0xC7: {
                const u32 bits = (op & 1) ? (w32 ? 32 : 16) : 8;
                e.e2(MIR_MOV, e.r(e.ores),
                     e.i(bits == 32 ? static_cast<i64>(static_cast<i32>(c.immediate0))
                                    : static_cast<i64>(c.immediate0 & (bits == 16 ? 0xFFFFu : 0xFFu))));
                if (c.ea.is_reg) {
                    store_reg_operand(e, rm, bits, e.ores);
                } else {
                    emit_ea(e, c);
                    mem_write(e, ea_seg(c), e.tea, bits / 8, e.ores, SK_CACHED);
                }
                return;
            }
            case 0xA0: case 0xA1: case 0xA2: case 0xA3: {
                const u32 seg = c.seg_override < 0 ? static_cast<u32>(SEG_DS)
                                                   : static_cast<u32>(c.seg_override);
                const u32 bits = (op & 1) ? (w32 ? 32 : 16) : 8;
                e.e2(MIR_MOV, e.r(e.tea), e.i(static_cast<i64>(static_cast<i32>(c.immediate0))));
                if (op < 0xA2) {
                    mem_read(e, seg, e.tea, bits / 8, e.ores, SK_RD);
                    if (bits == 32) sx32(e, e.ores);
                    store_reg_operand(e, 0, bits, e.ores);
                } else {
                    load_reg_operand(e, 0, bits, e.ores);
                    mem_write(e, seg, e.tea, bits / 8, e.ores, SK_RD);
                }
                return;
            }
            case 0x0F: {
                const u8 op2 = c.opcode2;
                if (op2 == 0xA0 || op2 == 0xA8) { // PUSH FS/GS
                    const u32 seg = op2 == 0xA0 ? SEG_FS : SEG_GS;
                    e.e2(MIR_MOV, e.r(e.tval), e.m(MIR_T_U16, e.L->segsel[seg], e.cpu));
                    if (w32) emit_push32v(e, e.tval); else emit_push16v(e, e.tval);
                    return;
                }
                if (op2 >= 0x40 && op2 <= 0x4F) { // CMOVcc Gv,Ev
                    // Intel performs the source read even when the condition is false.
                    if (w32) {
                        load_rm32_sx(e, c, e.ores);
                    } else if (c.ea.is_reg) {
                        e.get16(rm, e.ores);
                    } else {
                        emit_ea(e, c);
                        mem_read(e, ea_seg(c), e.tea, 2, e.ores, SK_CACHED);
                    }
                    e.pin(regf);
                    MIR_label_t Ltaken = e.lab(), Ldone = e.lab();
                    emit_cond_branch(e, op2 & 0x0F, Ltaken);
                    e.jmp(Ldone);
                    e.place(Ltaken);
                    if (w32) e.set32(regf, e.ores);
                    else e.set16(regf, e.ores);
                    e.place(Ldone);
                    return;
                }
                if (op2 >= 0x80 && op2 <= 0x8F) { // Jcc rel16/32
                    const i64 nt = static_cast<i64>(e.next_offset());
                    const i64 tk = nt + static_cast<i64>(static_cast<i32>(c.immediate0));
                    MIR_label_t Lt = e.lab(), Ld = e.lab();
                    emit_cond_branch(e, op2 & 0x0F, Lt);
                    store_eip(e, nt);
                    e.jmp(Ld);
                    e.place(Lt);
                    store_eip(e, tk, true);
                    e.place(Ld);
                    return;
                }
                if (op2 >= 0x90 && op2 <= 0x9F) { // SETcc r/m8
                    MIR_reg_t cond = emit_cond(e, op2 & 0x0F);
                    e.e2(MIR_MOV, e.r(e.ores), e.r(cond));
                    if (c.ea.is_reg) {
                        e.set8(rm, e.ores);
                    } else {
                        emit_ea(e, c);
                        mem_write(e, ea_seg(c), e.tea, 1, e.ores, SK_CACHED);
                    }
                    return;
                }
                if (op2 == 0x31) { // RDTSC: EDX:EAX = cycle counter
                    if (e.cpl != 0) { // CR4.TSD + CR0.PE gate RDTSC to CPL0
                        MIR_label_t Lok = e.lab();
                        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_I32, e.L->cr4, e.cpu));
                        e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(4));
                        e.br(MIR_BEQ, Lok, e.r(e.t0), e.i(0)); // TSD clear -> allowed
                        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_I32, e.L->cr0, e.cpu));
                        e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1));
                        e.br(MIR_BEQ, Lok, e.r(e.t0), e.i(0)); // real mode -> allowed
                        if (nb->region) {
                            ectx fault = e;
                            emit_indexed_ci_bail(fault, nb, e.k);
                        } else {
                            {
                                const typename ectx::noreturn_arm arm(e);
                                e.stage_fault();
                                e.e3(MIR_ADD, e.r(e.t5), e.r(e.veip), e.i(e.offs[e.k]));
                                e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->eip, e.cpu), e.r(e.t5));
                                e.call_rv0(reinterpret_cast<const void *>(&h_gp13), e.p_r0, e.t0);
                                e.jmp(e.Lexit);
                            }
                        }
                        e.place(Lok);
                    }
                    if (e.st->dynamic_timing) {
                        e.put(MIR_new_insn(e.mc, MIR_READ_COUNTER, e.r(e.t1)));
                        e.e3(MIR_SUB, e.r(e.t1), e.r(e.t1),
                             e.m(MIR_T_U64, e.L->dynamic_tsc_counter_start, e.cpu));
                        e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_U64, e.L->dynamic_tsc_per_tick, e.cpu));
                        e.e3(MIR_URSH, e.r(e.t3), e.r(e.t2), e.i(32)); // I
                        e.e2(MIR_UEXT32, e.r(e.t2), e.r(e.t2)); // F
                        e.e3(MIR_MUL, e.r(e.t4), e.r(e.t1), e.r(e.t3));
                        e.e3(MIR_URSH, e.r(e.t3), e.r(e.t1), e.i(32));
                        e.e3(MIR_MUL, e.r(e.t3), e.r(e.t3), e.r(e.t2));
                        e.e3(MIR_ADD, e.r(e.t4), e.r(e.t4), e.r(e.t3));
                        e.e2(MIR_UEXT32, e.r(e.t1), e.r(e.t1));
                        e.e3(MIR_MUL, e.r(e.t1), e.r(e.t1), e.r(e.t2));
                        e.e3(MIR_URSH, e.r(e.t1), e.r(e.t1), e.i(32));
                        e.e3(MIR_ADD, e.r(e.t1), e.r(e.t1), e.r(e.t4));
                        e.e3(MIR_ADD, e.r(e.t1), e.r(e.t1),
                             e.m(MIR_T_U64, e.L->dynamic_tsc_base, e.cpu));
                        e.e3(MIR_ADD, e.r(e.t1), e.r(e.t1),
                             e.m(MIR_T_U64, e.L->tsc_offset, e.cpu));
                        e.set32(0, e.t1); // EAX = low 32
                        e.e3(MIR_URSH, e.r(e.t2), e.r(e.t1), e.i(32));
                        e.set32(2, e.t2); // EDX = high 32
                        return;
                    }
                    e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_I64, e.L->ccdl, e.cpu));
                    e.e3(MIR_ADD, e.r(e.t1), e.r(e.t1), e.r(e.gbudget));
                    e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_I64, e.L->clock_bias, e.cpu));
                    e.e3(MIR_ADD, e.r(e.t1), e.r(e.t1), e.r(e.t2));
                    e.e3(MIR_ADD, e.r(e.t1), e.r(e.t1),
                         e.i(static_cast<i64>(e.prefix[e.k])));
                    if (e.st->timestamp_rate_numerator) {
                        e.e3(MIR_SUB, e.r(e.t1), e.r(e.t1),
                             e.m(MIR_T_U64, e.L->timestamp_epoch_cycles, e.cpu));
                        e.e2(MIR_MOV, e.r(e.t2),
                             e.m(MIR_T_U32, e.L->timestamp_rate_denominator, e.cpu));
                        e.e3(MIR_UDIV, e.r(e.t3), e.r(e.t1), e.r(e.t2));
                        e.e3(MIR_MUL, e.r(e.t4), e.r(e.t3), e.r(e.t2));
                        e.e3(MIR_SUB, e.r(e.t1), e.r(e.t1), e.r(e.t4));
                        e.e3(MIR_MUL, e.r(e.t1), e.r(e.t1), e.i(e.st->timestamp_rate_numerator));
                        e.e3(MIR_UDIV, e.r(e.t1), e.r(e.t1), e.r(e.t2));
                        e.e3(MIR_MUL, e.r(e.t3), e.r(e.t3), e.i(e.st->timestamp_rate_numerator));
                        e.e3(MIR_ADD, e.r(e.t1), e.r(e.t1), e.r(e.t3));
                        e.e3(MIR_ADD, e.r(e.t1), e.r(e.t1),
                             e.m(MIR_T_U64, e.L->timestamp_epoch_value, e.cpu));
                    } else if (e.st->timestamp_tick_divisor != 1)
                        e.e3(MIR_UDIV, e.r(e.t1), e.r(e.t1), e.i(e.st->timestamp_tick_divisor));
                    e.e3(MIR_ADD, e.r(e.t1), e.r(e.t1),
                         e.m(MIR_T_U64, e.L->tsc_offset, e.cpu));
                    e.set32(0, e.t1); // EAX = low 32
                    e.e3(MIR_URSH, e.r(e.t2), e.r(e.t1), e.i(32));
                    e.set32(2, e.t2); // EDX = high 32
                    return;
                }
                if (op2 == 0x08 || op2 == 0x09) { // INVD/WBINVD
                    emit_invd(e);
                    return;
                }
                if (op2 == 0xA2) { // CPUID
                    emit_cpuid(e);
                    return;
                }
                if (op2 == 0xC7) { // CMPXCHG8B m64 (grp9 /1)
                    emit_cmpxchg8b(e, c);
                    return;
                }
                if (op2 == 0xAF) { // IMUL r, r/m : dest = dest * rm (16/32)
                    if (w32) {
                        e.e2(MIR_MOV, e.r(e.oa), e.r(e.GR(regf)));
                        load_rm32_sx(e, c, e.ob);
                        emit_imul32(e, nb, regf, e.oa, e.ob);
                    } else {
                        e.e2(MIR_EXT16, e.r(e.oa), e.r(e.GR(regf)));
                        load_rm16_sx(e, c, e.ob);
                        emit_imul16(e, regf, e.oa, e.ob);
                    }
                    return;
                }
                if (op2 == 0xBC || op2 == 0xBD) { // BSF / BSR
                    emit_bitscan(e, c, op2, w32 ? 32 : 16);
                    return;
                }
                if (op2 >= 0xC8 && op2 <= 0xCF) { // BSWAP r32 / o16 form
                    emit_bswap(e, op2, w32);
                    return;
                }
                if (op2 == 0xC0 || op2 == 0xC1) { // XADD
                    emit_xadd(e, c, (op2 & 1) ? (w32 ? 32 : 16) : 8);
                    return;
                }
                if (op2 == 0xB0 || op2 == 0xB1) { // CMPXCHG
                    emit_cmpxchg(e, c, (op2 & 1) ? (w32 ? 32 : 16) : 8);
                    return;
                }
                if (op2 == 0xA4 || op2 == 0xA5 || op2 == 0xAC || op2 == 0xAD) { // SHLD/SHRD
                    if (w32) emit_dshift(e, c, op2); else emit_dshift16(e, c, op2);
                    return;
                }
                if (op2 == 0xA3 || op2 == 0xAB || op2 == 0xB3 || op2 == 0xBB ||
                    op2 == 0xBA) { // BT/BTS/BTR/BTC
                    emit_bt(e, c, op2, w32 ? 32 : 16);
                    return;
                }
                // 0F B6/B7/BE/BF
                const u32 srcbits = (op2 & 1) ? 16 : 8;
                if (c.ea.is_reg) {
                    if (srcbits == 8) e.get8(rm, e.ores);
                    else e.get16(rm, e.ores);
                } else {
                    emit_ea(e, c);
                    mem_read(e, ea_seg(c), e.tea, srcbits / 8, e.ores, SK_CACHED);
                }
                if (op2 >= 0xBE) e.e2(srcbits == 8 ? MIR_EXT8 : MIR_EXT16, e.r(e.ores), e.r(e.ores));
                if (w32) e.set32_sx(regf, e.ores);
                else e.set16(regf, e.ores);
                return;
            }
            // ---- LEA -----------------------------------------------------------------------
            case 0x8D: {
                emit_ea(e, c);
                if (w32) e.set32(regf, e.tea);
                else e.set16(regf, e.tea);
                return;
            }
            // ---- INC/DEC r16/r32 -----------------------------------------------------------
            case 0x40: case 0x41: case 0x42: case 0x43:
            case 0x44: case 0x45: case 0x46: case 0x47:
            case 0x48: case 0x49: case 0x4A: case 0x4B:
            case 0x4C: case 0x4D: case 0x4E: case 0x4F: {
                const u32 bits = w32 ? 32 : 16;
                load_reg_operand(e, op & 7, bits, e.oa);
                e.e2(MIR_MOV, e.r(e.ob), e.i(1));
                e.alu((op & 8) ? ALU_sub : ALU_add, bits, false);
                store_reg_operand(e, op & 7, bits, e.ores);
                return;
            }
            // ---- PUSH/POP ------------------------------------------------------------------
            case 0x06: case 0x0E: case 0x16: case 0x1E: { // PUSH ES/CS/SS/DS
                const u32 seg = (op >> 3) & 3;
                e.e2(MIR_MOV, e.r(e.tval), e.m(MIR_T_U16, e.L->segsel[seg], e.cpu));
                if (w32) emit_push32v(e, e.tval); else emit_push16v(e, e.tval);
                return;
            }
            case 0x9C:
                emit_pushf(e, c);
                return;
            case 0x9D:
                emit_popf(e, c);
                return;
            case 0x50: case 0x51: case 0x52: case 0x53:
            case 0x54: case 0x55: case 0x56: case 0x57:
                e.e2(MIR_MOV, e.r(e.tval), e.r(e.GR(op & 7)));
                if (w32) emit_push32v(e, e.tval); else emit_push16v(e, e.tval);
                return;
            case 0x58: case 0x59: case 0x5A: case 0x5B:
            case 0x5C: case 0x5D: case 0x5E: case 0x5F:
                if (w32) {
                    emit_pop32(e, e.ores);
                    sx32(e, e.ores);
                    e.set32(op & 7, e.ores);
                } else {
                    emit_pop16(e, e.ores);
                    e.set16(op & 7, e.ores);
                }
                return;
            case 0x68: case 0x6A:
                if (w32) {
                    e.e2(MIR_MOV, e.r(e.tval),
                         e.i(op == 0x6A ? static_cast<i64>(static_cast<i32>(static_cast<i8>(c.immediate0)))
                                        : static_cast<i64>(static_cast<i32>(c.immediate0))));
                    emit_push32v(e, e.tval);
                } else { // osize16: PUSH imm16 (68) / sign-extended imm8 (6A)
                    e.e2(MIR_MOV, e.r(e.tval),
                         e.i(op == 0x6A ? static_cast<i64>(static_cast<i16>(static_cast<i8>(c.immediate0)))
                                        : static_cast<i64>(static_cast<i16>(c.immediate0))));
                    emit_push16v(e, e.tval);
                }
                return;
            case 0xC9: { // LEAVE: SS.B selects the temporary stack pointer, osize the pop
                const bool ss32 = stack32(e);
                const u32 size = w32 ? 4 : 2;
                e.e2(ss32 ? MIR_MOV : MIR_UEXT16, e.r(e.tea), e.r(e.GR(5)));
                mem_read(e, SEG_SS, e.tea, size, e.ores, SK_CACHED);
                e.e3(MIR_ADDS, e.r(e.tval), e.r(e.tea), e.i(size));
                stack_commit(e, e.tval);
                if (w32) { sx32(e, e.ores); e.set32(5, e.ores); }
                else e.set16(5, e.ores);
                return;
            }
            case 0x8F:
                emit_pop_rm32(e, c);
                return;
            // ---- IMUL (osize32) ------------------------------------------------------------
            case 0x69: case 0x6B: { // IMUL reg, r/m, imm : dest = rm * imm (16/32)
                if (w32) {
                    load_rm32_sx(e, c, e.oa);
                    e.e2(MIR_MOV, e.r(e.ob),
                         e.i(op == 0x6B ? static_cast<i64>(static_cast<i32>(static_cast<i8>(c.immediate0)))
                                        : static_cast<i64>(static_cast<i32>(c.immediate0))));
                    emit_imul32(e, nb, regf, e.oa, e.ob);
                } else {
                    load_rm16_sx(e, c, e.oa);
                    e.e2(MIR_MOV, e.r(e.ob),
                         e.i(op == 0x6B ? static_cast<i64>(static_cast<i32>(static_cast<i8>(c.immediate0)))
                                        : static_cast<i64>(static_cast<i32>(static_cast<i16>(c.immediate0)))));
                    emit_imul16(e, regf, e.oa, e.ob);
                }
                return;
            }
            // ---- ALU rows ------------------------------------------------------------------
            case 0x00: case 0x01: case 0x02: case 0x03: case 0x04: case 0x05:
            case 0x08: case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D:
            case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15:
            case 0x18: case 0x19: case 0x1A: case 0x1B: case 0x1C: case 0x1D:
            case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x25:
            case 0x28: case 0x29: case 0x2A: case 0x2B: case 0x2C: case 0x2D:
            case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35:
            case 0x38: case 0x39: case 0x3A: case 0x3B: case 0x3C: case 0x3D: {
                const u32 aop = (op >> 3) & 7;
                const u32 form = op & 7;
                const u32 bits = (op & 1) ? (w32 ? 32 : 16) : 8;
                if (form >= 4) { // acc, imm
                    load_reg_operand(e, 0, bits, e.oa);
                    e.e2(MIR_MOV, e.r(e.ob), e.i(imm_for(c, bits)));
                    e.alu(aop, bits);
                    if (aop != ALU_cmp) store_reg_operand(e, 0, bits, e.ores);
                    return;
                }
                const bool to_rm = form < 2;
                if (c.ea.is_reg) {
                    load_reg_operand(e, to_rm ? rm : regf, bits, e.oa);
                    load_reg_operand(e, to_rm ? regf : rm, bits, e.ob);
                    e.alu(aop, bits);
                    if (aop != ALU_cmp) store_reg_operand(e, to_rm ? rm : regf, bits, e.ores);
                    return;
                }
                const u32 seg = ea_seg(c);
                emit_ea(e, c);
                if (to_rm) { // rm(mem) OP= reg
                    if (aop == ALU_cmp) {
                        mem_read(e, seg, e.tea, bits / 8, e.oa, SK_CACHED);
                        load_reg_operand(e, regf, bits, e.ob);
                        e.alu(aop, bits);
                    } else {
                        mem_rmw_resolve(e, seg, e.tea, bits / 8, e.oa);
                        load_reg_operand(e, regf, bits, e.ob);
                        e.alu(aop, bits);
                        mem_rmw_commit(e, bits / 8, e.ores);
                    }
                } else { // reg OP= rm(mem)
                    load_reg_operand(e, regf, bits, e.oa);
                    mem_read(e, seg, e.tea, bits / 8, e.ob, SK_CACHED);
                    e.alu(aop, bits);
                    if (aop != ALU_cmp) store_reg_operand(e, regf, bits, e.ores);
                }
                return;
            }
            case 0x80: case 0x81: case 0x82: case 0x83: { // grp1: rm OP= imm
                const u32 aop = sub;
                const u32 bits = (op & 1) ? (w32 ? 32 : 16) : 8;
                if (c.ea.is_reg) {
                    load_reg_operand(e, rm, bits, e.oa);
                    e.e2(MIR_MOV, e.r(e.ob), e.i(imm_for(c, bits)));
                    e.alu(aop, bits);
                    if (aop != ALU_cmp) store_reg_operand(e, rm, bits, e.ores);
                    return;
                }
                const u32 seg = ea_seg(c);
                emit_ea(e, c);
                if (aop == ALU_cmp) {
                    mem_read(e, seg, e.tea, bits / 8, e.oa, SK_CACHED);
                    e.e2(MIR_MOV, e.r(e.ob), e.i(imm_for(c, bits)));
                    e.alu(aop, bits);
                } else {
                    mem_rmw_resolve(e, seg, e.tea, bits / 8, e.oa);
                    e.e2(MIR_MOV, e.r(e.ob), e.i(imm_for(c, bits)));
                    e.alu(aop, bits);
                    mem_rmw_commit(e, bits / 8, e.ores);
                }
                return;
            }
            case 0x84: case 0x85: { // TEST rm, r
                const u32 bits = (op & 1) ? (w32 ? 32 : 16) : 8;
                if (c.ea.is_reg) {
                    load_reg_operand(e, rm, bits, e.oa);
                } else {
                    emit_ea(e, c);
                    mem_read(e, ea_seg(c), e.tea, bits / 8, e.oa, SK_CACHED);
                }
                load_reg_operand(e, regf, bits, e.ob);
                e.alu(ALU_and, bits);
                return;
            }
            case 0xA8: case 0xA9: { // TEST acc, imm
                const u32 bits = (op & 1) ? (w32 ? 32 : 16) : 8;
                load_reg_operand(e, 0, bits, e.oa);
                e.e2(MIR_MOV, e.r(e.ob), e.i(imm_for(c, bits)));
                e.alu(ALU_and, bits, true,
                      bits < 32 && !(imm_for(c, bits) & (1ll << (bits - 1))));
                return;
            }
            case 0xF6: case 0xF7: { // grp3: TEST imm / NOT / NEG
                const u32 bits = (op & 1) ? (w32 ? 32 : 16) : 8;
                if (sub <= 1) { // TEST rm, imm
                    if (c.ea.is_reg) {
                        if (bits == 8 && rm == 4 && e.k == e.x87_compare_test_cell)
                            e.e2(MIR_MOV, e.r(e.oa), e.r(e.x87_compare_ah));
                        else
                            load_reg_operand(e, rm, bits, e.oa);
                    } else {
                        emit_ea(e, c);
                        mem_read(e, ea_seg(c), e.tea, bits / 8, e.oa, SK_CACHED);
                    }
                    e.e2(MIR_MOV, e.r(e.ob), e.i(imm_for(c, bits)));
                    e.alu(ALU_and, bits, true,
                          bits < 32 && !(imm_for(c, bits) & (1ll << (bits - 1))));
                    return;
                }
                if (sub == 4 || sub == 5) { // MUL / IMUL
                    if (bits == 32) emit_muldiv32(e, c, sub);
                    else emit_muldiv_bw(e, c, sub, bits);
                    return;
                }
                if (sub == 6 || sub == 7) { // DIV / IDIV
                    e.commit_deferred_nzcv(ectx::NZR_CLOBBER);
                    if (bits == 32) emit_div32(e, c, sub, e.k);
                    else if (sub == 6) emit_div286u(e, c, bits, e.k); // byte/word unsigned DIV
                    else emit_div286s(e, c, bits, e.k); // byte/word signed IDIV
                    return;
                }
                const bool is_not = sub == 2;
                if (c.ea.is_reg) {
                    load_reg_operand(e, rm, bits, e.oa);
                    if (is_not) {
                        if (bits == 32) e.e3(MIR_XORS, e.r(e.ores), e.r(e.oa), e.i(-1));
                        else e.e3(MIR_XOR, e.r(e.ores), e.r(e.oa), e.i((1ll << bits) - 1));
                    } else {
                        e.e2(MIR_MOV, e.r(e.ob), e.r(e.oa)); // NEG: 0 - value
                        e.e2(MIR_MOV, e.r(e.oa), e.i(0));
                        e.alu(ALU_sub, bits);
                    }
                    store_reg_operand(e, rm, bits, e.ores);
                    return;
                }
                emit_ea(e, c);
                mem_rmw_resolve(e, ea_seg(c), e.tea, bits / 8, e.oa);
                if (is_not) {
                    if (bits == 32) e.e3(MIR_XORS, e.r(e.ores), e.r(e.oa), e.i(-1));
                    else e.e3(MIR_XOR, e.r(e.ores), e.r(e.oa), e.i((1ll << bits) - 1));
                } else {
                    e.e2(MIR_MOV, e.r(e.ob), e.r(e.oa));
                    e.e2(MIR_MOV, e.r(e.oa), e.i(0));
                    e.alu(ALU_sub, bits);
                }
                mem_rmw_commit(e, bits / 8, e.ores);
                return;
            }
            case 0xFE: case 0xFF: {
                if (sub <= 1) { // INC/DEC r/m
                    const u32 bits = op == 0xFE ? 8 : (w32 ? 32 : 16);
                    if (c.ea.is_reg) {
                        load_reg_operand(e, rm, bits, e.oa);
                        e.e2(MIR_MOV, e.r(e.ob), e.i(1));
                        e.alu(sub ? ALU_sub : ALU_add, bits, false);
                        store_reg_operand(e, rm, bits, e.ores);
                    } else {
                        emit_ea(e, c);
                        mem_rmw_resolve(e, ea_seg(c), e.tea, bits / 8, e.oa);
                        e.e2(MIR_MOV, e.r(e.ob), e.i(1));
                        e.alu(sub ? ALU_sub : ALU_add, bits, false);
                        mem_rmw_commit(e, bits / 8, e.ores);
                    }
                    return;
                }
                if (sub == 6) { // PUSH r/m16/32
                    if (c.ea.is_reg) {
                        e.e2(MIR_MOV, e.r(e.tval), e.r(e.GR(rm)));
                    } else {
                        emit_ea(e, c);
                        mem_read(e, ea_seg(c), e.tea, w32 ? 4 : 2, e.tval, SK_CACHED);
                    }
                    emit_stack_push(e, e.tval, w32 ? 4 : 2);
                    return;
                }
                // sub 2 (CALL near indirect) / sub 4 (JMP near indirect)
                if (c.ea.is_reg) {
                    e.e2(MIR_MOV, e.r(e.ores), e.r(e.GR(rm)));
                } else {
                    emit_ea(e, c);
                    mem_read(e, ea_seg(c), e.tea, w32 ? 4 : 2, e.ores, SK_CACHED);
                }
                if (!w32 || !(e.snap & C::NSM_CS4G) || e.cs_pin_bit)
                    e.e2(w32 ? MIR_UEXT32 : MIR_UEXT16, e.r(e.ores), e.r(e.ores));
                check_code_target(e, e.ores);
                if (sub == 2) {
                    e.e3(MIR_ADD, e.r(e.tval), e.r(e.veip), e.i(e.next_offset()));
                    emit_stack_push(e, e.tval, w32 ? 4 : 2);
                }
                store_eip_reg(e, e.ores);
                return;
            }
            // ---- shifts --------------------------------------------------------------------
            case 0xC0: case 0xC1: case 0xD0: case 0xD1: {
                const u32 bits = (op & 1) ? (w32 ? 32 : 16) : 8;
                const u32 count = (op >= 0xD0) ? 1u : (c.immediate0 & 0x1Fu);
                if (count == 0) { // no flags/data write; P6 still checks paging write intent
                    if (!c.ea.is_reg) {
                        emit_ea(e, c);
#if defined(EMUSYNE_X64_PARA)
                        if constexpr (C::traits::isa686) mem_rmw_resolve(e, ea_seg(c), e.tea, bits / 8, e.oa);
                        else
#endif
                        mem_read(e, ea_seg(c), e.tea, bits / 8, e.oa, SK_CACHED);
                    }
                    return;
                }
                if (c.ea.is_reg) {
                    load_reg_operand(e, rm, bits, e.oa);
                    shift_const(e, sub, bits, count);
                    store_reg_operand(e, rm, bits, e.ores);
                } else {
                    emit_ea(e, c);
                    mem_rmw_resolve(e, ea_seg(c), e.tea, bits / 8, e.oa);
                    shift_const(e, sub, bits, count);
                    mem_rmw_commit(e, bits / 8, e.ores);
                }
                return;
            }
            case 0xD2: case 0xD3: { // CL-count shift/rotate, byte/word/dword
                const u32 bits = (op & 1) ? (w32 ? 32u : 16u) : 8u;
                const u32 sz = bits / 8;
                e.e3(MIR_AND, e.r(e.tcnt), e.r(e.GR(1)), e.i(0x1F));
                const bool memf = !c.ea.is_reg;
                // Byte encodings 4..7 name AH..BH, hence the underlying GPR is rm&3.
                if (memf) emit_ea(e, c);
                else e.pin(bits == 8 ? (rm & 3) : rm);
                MIR_label_t Lzero = e.lab(), Ldone = e.lab();
                e.br(MIR_BEQ, Lzero, e.r(e.tcnt), e.i(0));
                if (memf) {
                    mem_rmw_resolve(e, ea_seg(c), e.tea, sz, e.oa);
                    if (bits == 32) sx32(e, e.oa);
                    else e.e3(MIR_AND, e.r(e.oa), e.r(e.oa), e.i((1ll << bits) - 1));
                } else {
                    load_reg_operand(e, rm, bits, e.oa);
                }
                if (bits == 32) shift32_cl(e, sub);
                else if (bits == 16) shift_narrow_cl<16>(e, sub);
                else shift_narrow_cl<8>(e, sub);
                if (memf) mem_rmw_commit(e, sz, e.ores);
                else if (bits == 32) e.set32(rm, e.ores);
                else if (bits == 16) e.set16(rm, e.ores);
                else e.set8(rm, e.ores);
                e.jmp(Ldone);
                e.place(Lzero);
                if (memf) {
#if defined(EMUSYNE_X64_PARA)
                    if constexpr (C::traits::isa686) mem_rmw_resolve(e, ea_seg(c), e.tea, sz, e.oa);
                    else
#endif
                    mem_read(e, ea_seg(c), e.tea, sz, e.oa, SK_CACHED);
                }
                e.place(Ldone);
                return;
            }
            // ---- control flow ---------------------------------------------------------------
            case 0x70: case 0x71: case 0x72: case 0x73:
            case 0x74: case 0x75: case 0x76: case 0x77:
            case 0x78: case 0x79: case 0x7A: case 0x7B:
            case 0x7C: case 0x7D: case 0x7E: case 0x7F: {
                const i64 nt = static_cast<i64>(e.next_offset());
                const i64 tk = nt + static_cast<i64>(static_cast<i8>(c.immediate0));
                MIR_label_t Lt = e.lab(), Ld = e.lab();
                emit_cond_branch(e, op & 0x0F, Lt);
                store_eip(e, nt);
                e.jmp(Ld);
                e.place(Lt);
                store_eip(e, tk, true);
                e.place(Ld);
                return;
            }
            case 0xE9:
                store_eip(e, static_cast<i64>(e.next_offset()) +
                                 static_cast<i64>(static_cast<i32>(c.immediate0)), true);
                return;
            case 0xEB:
                store_eip(e, static_cast<i64>(e.next_offset()) +
                                 static_cast<i64>(static_cast<i8>(c.immediate0)), true);
                return;
            case 0xE8: { // near CALL: validate target before the faultable stack store
                if (w32 && (e.snap & C::NSM_CS4G)) {
                    e.req |= C::NSM_CS4G;
                    e.e3(MIR_ADD, e.r(e.tval), e.r(e.veip), e.i(e.next_offset()));
                    emit_push32v(e, e.tval);
                    store_eip(e, static_cast<i64>(e.next_offset()) +
                        static_cast<i64>(static_cast<i32>(c.immediate0)));
                    return;
                }
                const i64 target = static_cast<i64>(e.next_offset()) +
                    static_cast<i64>(static_cast<i32>(c.immediate0));
                branch_target(e, e.ores, target);
                e.e3(MIR_ADD, e.r(e.tval), e.r(e.veip), e.i(e.next_offset()));
                emit_stack_push(e, e.tval, w32 ? 4 : 2);
                store_eip_reg(e, e.ores);
                return;
            }
            case 0xC2: case 0xC3: { // near RET; retain ESP until target validation succeeds
                if (w32 && (e.snap & C::NSM_SS32) && (e.snap & C::NSM_CS4G) && !e.cs_pin_bit) {
                    e.req |= C::NSM_SS32 | C::NSM_CS4G;
                const u32 imm = op == 0xC2 ? (c.immediate0 & 0xFFFFu) : 0u;
                if (nb->region) {
                    e.e2(MIR_MOV, e.r(e.tea), e.r(e.GR(4)));
                    mem_read(e, SEG_SS, e.tea, 4, e.ores, SK_CACHED);
                    e.e3(MIR_ADDS, e.r(e.tea), e.r(e.GR(4)), e.i(4 + static_cast<i64>(imm)));
                    e.set32(4, e.tea);
                    store_eip_reg(e, e.ores);
                    return;
                }
                MIR_label_t Lslow = e.lab(), Ldone = e.lab();
                e.pin(4);
                e.e2(MIR_MOV, e.r(e.tea), e.r(e.GR(4)));
                const bool raw_access = e.raw_read_active()
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
                    && !e.block_force_slow
#endif
                    ;
                const MIR_reg_t raw_linear = raw_access
                    ? lockstep_capture_raw_linear(e, SEG_SS, e.tea, false) : e.tea;
                fast_addr(e, SEG_SS, e.tea, 4, false, Lslow);
                if (raw_access) e.stage_raw_access();
                else checked_access_site(e);
                e.e2(MIR_MOV, e.r(e.ores), e.m(MIR_T_U32, 0, e.taddr));
                if (raw_access) {
                    e.clear_staged_adj();
                    lockstep_raw_read(e, raw_linear, 4, e.ores);
                } else {
                    checked_access_done(e);
                }
                e.e3(MIR_ADDS, e.r(e.tea), e.r(e.GR(4)), e.i(4 + static_cast<i64>(imm)));
                e.set32(4, e.tea);
                store_eip_reg(e, e.ores);
                e.jmp(Ldone);
                e.place(Lslow);
                e.stage_fault(true);
                e.gpr_full_helper_release();
                e.call_v1(reinterpret_cast<const void *>(&h_ret_near32), e.p_c1, e.i(imm));
                e.e2(MIR_MOV, e.r(e.greg[4]), e.m(MIR_T_I32, e.L->reg[4], e.cpu));
                e.gload[4] = true;
                e.gdirty[4] = true;
                e.gpr_full_helper_acquire();
#if X86_JIT_PC_RESIDENT
                e.e2(MIR_MOV, e.r(e.gpc), e.m(MIR_T_U32, e.L->eip, e.cpu));
#endif
                e.did_eip = true;
                e.place(Ldone);
                return;
                }
                const u32 imm = op == 0xC2 ? (c.immediate0 & 0xFFFFu) : 0u;
                const u32 size = w32 ? 4 : 2;
                e.pin(4);
                stack_offset(e, e.tea);
                mem_read(e, SEG_SS, e.tea, size, e.ores, SK_CACHED);
                check_code_target(e, e.ores);
                stack_offset(e, e.tea, size + imm);
                stack_commit(e, e.tea);
                store_eip_reg(e, e.ores);
                return;
            }
            case 0xE0: case 0xE1: case 0xE2: case 0xE3: { // LOOP/LOOPE/LOOPNE/JCXZ
                if (c.asize32 && c.osize32 && (e.snap & C::NSM_CS4G)) {
                    e.req |= C::NSM_CS4G;
                // Every member of this family preserves architectural EFLAGS.
                e.commit_deferred_nzcv(ectx::NZR_BRANCH);
                const i64 nt = static_cast<i64>(e.next_offset());
                const i64 tk = nt + static_cast<i64>(static_cast<i8>(c.immediate0));
                if (op == 0xE3) {
                    e.e3(MIR_EQS, e.r(e.t1), e.r(e.GR(1)), e.i(0));
                } else {
                    e.e3(MIR_SUBS, e.r(e.ores), e.r(e.GR(1)), e.i(1));
                    e.set32(1, e.ores);
                    e.e3(MIR_NES, e.r(e.t1), e.r(e.ores), e.i(0));
                    if (op == 0xE0) { // LOOPNE: taken &= !ZF
                        e.ldf(e.L->f_zf, e.t5);
                        e.e3(MIR_XOR, e.r(e.t5), e.r(e.t5), e.i(1));
                        e.e3(MIR_AND, e.r(e.t1), e.r(e.t1), e.r(e.t5));
                    } else if (op == 0xE1) { // LOOPE: taken &= ZF
                        e.ldf(e.L->f_zf, e.t5);
                        e.e3(MIR_AND, e.r(e.t1), e.r(e.t1), e.r(e.t5));
                    }
                }
                MIR_label_t Lt = e.lab(), Ld = e.lab();
                e.br(MIR_BNE, Lt, e.r(e.t1), e.i(0));
                store_eip(e, nt);
                e.jmp(Ld);
                e.place(Lt);
                store_eip(e, tk);
                e.place(Ld);
                return;
                }
                // Every member of this family preserves architectural EFLAGS.
                e.commit_deferred_nzcv(ectx::NZR_BRANCH);
                const i64 nt = static_cast<i64>(e.next_offset());
                const i64 tk = nt + static_cast<i64>(static_cast<i8>(c.immediate0));
                e.pin(1);
                e.e2(c.asize32 ? MIR_UEXT32 : MIR_UEXT16, e.r(e.ores), e.r(e.GR(1)));
                if (op == 0xE3) {
                    e.e3(MIR_EQS, e.r(e.t1), e.r(e.ores), e.i(0));
                } else {
                    e.e3(MIR_SUBS, e.r(e.ores), e.r(e.ores), e.i(1));
                    if (!c.asize32) e.e2(MIR_UEXT16, e.r(e.ores), e.r(e.ores));
                    e.e3(MIR_NES, e.r(e.t1), e.r(e.ores), e.i(0));
                    if (op == 0xE0) { // LOOPNE: taken &= !ZF
                        e.ldf(e.L->f_zf, e.t5);
                        e.e3(MIR_XOR, e.r(e.t5), e.r(e.t5), e.i(1));
                        e.e3(MIR_AND, e.r(e.t1), e.r(e.t1), e.r(e.t5));
                    } else if (op == 0xE1) { // LOOPE: taken &= ZF
                        e.ldf(e.L->f_zf, e.t5);
                        e.e3(MIR_AND, e.r(e.t1), e.r(e.t1), e.r(e.t5));
                    }
                }
                MIR_label_t Lt = e.lab(), Ld = e.lab();
                e.br(MIR_BNE, Lt, e.r(e.t1), e.i(0));
                store_eip(e, nt);
                e.jmp(Ld);
                e.place(Lt);
                store_eip(e, tk, true);
                e.place(Ld);
                // An invalid taken target faults with the original count still intact.
                if (op != 0xE3) {
                    if (c.asize32) e.set32(1, e.ores);
                    else e.set16(1, e.ores);
                }
                return;
            }
            // ---- XCHG ----------------------------------------------------------------------
            case 0x86: case 0x87: {
                const u32 bits = (op & 1) ? (w32 ? 32 : 16) : 8;
                if (c.ea.is_reg) {
                    load_reg_operand(e, rm, bits, e.ores);
                    load_reg_operand(e, regf, bits, e.tval);
                    store_reg_operand(e, rm, bits, e.tval);
                    if (bits == 32) sx32(e, e.ores);
                    store_reg_operand(e, regf, bits, e.ores);
                } else {
                    emit_ea(e, c);
                    mem_rmw_resolve(e, ea_seg(c), e.tea, bits / 8, e.ores);
                    load_reg_operand(e, regf, bits, e.tval);
                    mem_rmw_commit(e, bits / 8, e.tval);
                    if (bits == 32) sx32(e, e.ores);
                    store_reg_operand(e, regf, bits, e.ores);
                }
                return;
            }
            case 0x90: case 0x91: case 0x92: case 0x93:
            case 0x94: case 0x95: case 0x96: case 0x97: {
                if (op == 0x90) return; // XCHG (E)AX,(E)AX == NOP
                const u32 bits = w32 ? 32 : 16;
                load_reg_operand(e, 0, bits, e.ores);
                load_reg_operand(e, op & 7, bits, e.tval);
                if (bits == 32) sx32(e, e.tval);
                store_reg_operand(e, 0, bits, e.tval);
                if (bits == 32) sx32(e, e.ores);
                store_reg_operand(e, op & 7, bits, e.ores);
                return;
            }
            // ---- Decimal/ASCII adjust (the CI's 286+ flag contract) ------------------------
            case 0x27: case 0x2F: case 0x37: case 0x3F: {
                const bool subtract = op == 0x2f || op == 0x3f;
                const bool ascii = op == 0x37 || op == 0x3f;
                e.get8(0, e.oa); // entry AL; all tests use this value
                e.ldf(e.L->f_af, e.t1);
                e.e3(MIR_AND, e.r(e.t2), e.r(e.oa), e.i(15));
                e.e3(MIR_UGT, e.r(e.t2), e.r(e.t2), e.i(9));
                e.e3(MIR_OR, e.r(e.t1), e.r(e.t1), e.r(e.t2));
                e.e3(MIR_AND, e.r(e.t1), e.r(e.t1), e.i(1)); // low adjust, new AF
                e.e3(MIR_MUL, e.r(e.ob), e.r(e.t1), e.i(6));
                if (ascii) {
                    e.e2(MIR_UEXT16, e.r(e.ores), e.r(e.GR(0)));
                    e.e3(subtract ? MIR_SUB : MIR_ADD,
                         e.r(e.ores), e.r(e.ores), e.r(e.ob));
                    e.e2(MIR_UEXT16, e.r(e.ores), e.r(e.ores));
                    e.e2(MIR_UEXT8, e.r(e.t3), e.r(e.ores)); // pre-mask AL for SZP
                    // OF is the performed byte adjustment's signed overflow.
                    e.e3(MIR_XOR, e.r(e.t2), e.r(e.oa),
                         subtract ? e.i(6) : e.r(e.t3));
                    e.e3(MIR_XOR, e.r(e.t4),
                         subtract ? e.r(e.oa) : e.i(6), e.r(e.t3));
                    e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.r(e.t4));
                    e.e3(MIR_URSH, e.r(e.t2), e.r(e.t2), e.i(7));
                    e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.r(e.t1));
                    e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(1));
                    e.e3(MIR_URSH, e.r(e.t4), e.r(e.ores), e.i(8));
                    e.e2(MIR_UEXT8, e.r(e.t4), e.r(e.t4));
                    e.e3(subtract ? MIR_SUB : MIR_ADD,
                         e.r(e.t4), e.r(e.t4), e.r(e.t1));
                    e.e2(MIR_UEXT8, e.r(e.t4), e.r(e.t4));
                    e.e3(MIR_AND, e.r(e.ores), e.r(e.ores), e.i(15));
                    e.e3(MIR_LSH, e.r(e.t4), e.r(e.t4), e.i(8));
                    e.e3(MIR_OR, e.r(e.ores), e.r(e.ores), e.r(e.t4));
                    e.set16(0, e.ores);
                    e.stf(e.L->f_af, e.t1);
                    e.stf(e.L->f_cf, e.t1);
                    e.stf(e.L->f_of, e.t2);
                    e.szp(e.t3, 8); // uses AL before final mask
                } else {
                    e.ldf(e.L->f_cf, e.t5);
                    e.e3(MIR_UGT, e.r(e.t2), e.r(e.oa), e.i(0x99));
                    e.e3(MIR_OR, e.r(e.t2), e.r(e.t2), e.r(e.t5));
                    e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(1)); // high adjust
                    e.e3(subtract ? MIR_SUB : MIR_ADD,
                         e.r(e.ores), e.r(e.oa), e.r(e.ob));
                    e.e2(MIR_UEXT8, e.r(e.ores), e.r(e.ores));
                    // ORs the overflow of each performed step.
                    e.e3(MIR_XOR, e.r(e.t3), e.r(e.oa),
                         subtract ? e.i(6) : e.r(e.ores));
                    e.e3(MIR_XOR, e.r(e.t4),
                         subtract ? e.r(e.oa) : e.i(6), e.r(e.ores));
                    e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.r(e.t4));
                    e.e3(MIR_URSH, e.r(e.t3), e.r(e.t3), e.i(7));
                    e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.r(e.t1));
                    if (subtract) e.e3(MIR_ULT, e.r(e.t5), e.r(e.oa), e.i(6));
                    e.e3(MIR_MUL, e.r(e.ob), e.r(e.t2), e.i(0x60));
                    e.e3(subtract ? MIR_SUB : MIR_ADD,
                         e.r(e.t4), e.r(e.ores), e.r(e.ob));
                    e.e2(MIR_UEXT8, e.r(e.t4), e.r(e.t4));
                    e.e3(MIR_XOR, e.r(e.ob), e.r(e.ores),
                         subtract ? e.i(0x60) : e.r(e.t4));
                    e.e3(MIR_XOR, e.r(e.ores),
                         subtract ? e.r(e.ores) : e.i(0x60), e.r(e.t4));
                    e.e3(MIR_AND, e.r(e.ob), e.r(e.ob), e.r(e.ores));
                    e.e3(MIR_URSH, e.r(e.ob), e.r(e.ob), e.i(7));
                    e.e3(MIR_AND, e.r(e.ob), e.r(e.ob), e.r(e.t2));
                    e.e3(MIR_OR, e.r(e.t3), e.r(e.t3), e.r(e.ob));
                    e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(1));
                    e.set8(0, e.t4);
                    e.stf(e.L->f_af, e.t1);
                    if (subtract) {
                        e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.r(e.t1));
                        e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.r(e.t2));
                        e.stf(e.L->f_cf, e.t5);
                    } else e.stf(e.L->f_cf, e.t2);
                    e.stf(e.L->f_of, e.t3);
                    e.szp(e.t4, 8);
                }
                return;
            }
            // ---- CBW/CWD -------------------------------------------------------------------
            case 0x98:
                if (w32) { // CWDE
                    e.e2(MIR_EXT16, e.r(e.ores), e.r(e.GR(0)));
                    e.set32(0, e.ores);
                } else { // CBW
                    e.e2(MIR_EXT8, e.r(e.ores), e.r(e.GR(0)));
                    e.set16(0, e.ores);
                }
                return;
            case 0x99:
                if (w32) { // CDQ
                    e.e3(MIR_RSHS, e.r(e.ores), e.r(e.GR(0)), e.i(31));
                    e.set32(2, e.ores);
                } else { // CWD
                    e.e2(MIR_EXT16, e.r(e.t1), e.r(e.GR(0)));
                    e.e3(MIR_RSH, e.r(e.ores), e.r(e.t1), e.i(15));
                    e.set16(2, e.ores);
                }
                return;
            default:
                abort();
        }
    }

    static void emit_cell(ectx &e, native_block *nb) {
#if defined(PC_CI_NATIVE_LINKED_CI_DIAG)
        emit_linked_ci_cell(e, nb);
#else
        emit_cell_production(e, nb);
#endif
    }
