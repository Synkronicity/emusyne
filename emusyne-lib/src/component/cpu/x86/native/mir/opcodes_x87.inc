    enum : u32 {
        XI_NONE = 0,
        XI_FLD32, // D9 /0 m32
        XI_FLD64, // DD /0 m64
        XI_FST32, // D9 /2 m32
        XI_FSTP32, // D9 /3 m32
        XI_FST64, // DD /2 m64
        XI_FSTP64, // DD /3 m64
        XI_FISTP64, // DF /7 m64
        XI_FIST32, // DB /2 m32
        XI_FISTP32, // DB /3 m32
        XI_FILD32, // DB /0 m32
        XI_FILD64, // DF /5 m64
        XI_ARITH_M32, // D8 arith m32
        XI_ARITH_M64, // DC arith m64
        XI_ARITH_I32, // DA arith m32
        XI_ARITH_REG, // D8 reg: st0 <- st0 op st(i)
        XI_ARITH_STI, // DC/DE reg: st(i) <- st(i) op st0 (DE pops; 4/5 and 6/7 exchanged)
        XI_FXCH, // D9 C8+i
        XI_FLD_ST, // D9 C0+i
        XI_FST_ST, // DD D0+i
        XI_FSTP_ST, // DD D8+i
        XI_FCHS, // D9 E0
        XI_FABS, // D9 E1
        XI_FSQRT, // D9 FA
        XI_FRNDINT, // D9 FC
#if defined(PC_CI_NATIVE_X87_COMPARE_INLINE)
        XI_CMP_M32, // D8 /2,/3 m32: FCOM/FCOMP
        XI_CMP_M64, // DC /2,/3 m64: FCOM/FCOMP
        XI_CMP_REG, // D8/DC /2,/3 ST(i): FCOM/FCOMP
        XI_FCOMPP, // DE D9: compare ST0/ST1 and pop twice
#endif
#ifdef PC_CI_NATIVE_X87_D9_SIMPLE_CONST_INLINE
        XI_FLD1, // D9 E8
        XI_FLDZ, // D9 EE
#endif
    };
    static u32 x87_inline_kind(const cell_t &c) {
        const u8 op = c.opcode, m = c.modrm;
        const u8 rf = static_cast<u8>((m >> 3) & 7);
        const bool arith = rf == X87::OP_add || rf == X87::OP_mul || rf == X87::OP_sub ||
                           rf == X87::OP_subr || rf == X87::OP_div || rf == X87::OP_divr;
        if (!c.ea.is_reg) {
            if (op == 0xD9 && rf == 0) return XI_FLD32;
            if (op == 0xDD && rf == 0) return XI_FLD64;
            if (op == 0xD9 && rf == 2) return XI_FST32;
            if (op == 0xD9 && rf == 3) return XI_FSTP32;
            if (op == 0xDD && rf == 2) return XI_FST64;
            if (op == 0xDD && rf == 3) return XI_FSTP64;
            if (op == 0xDF && rf == 7) return XI_FISTP64;
            if (op == 0xDB && rf == 2) return XI_FIST32;
            if (op == 0xDB && rf == 3) return XI_FISTP32;
            if (op == 0xDB && rf == 0) return XI_FILD32;
            if (op == 0xDF && rf == 5) return XI_FILD64;
            if (op == 0xD8 && arith) return XI_ARITH_M32;
            if (op == 0xDC && arith) return XI_ARITH_M64;
            if (op == 0xDA && arith) return XI_ARITH_I32;
#if defined(PC_CI_NATIVE_X87_COMPARE_INLINE)
            if (op == 0xD8 && (rf == X87::OP_cmp || rf == X87::OP_cmpp)) return XI_CMP_M32;
            if (op == 0xDC && (rf == X87::OP_cmp || rf == X87::OP_cmpp)) return XI_CMP_M64;
#endif
            return XI_NONE;
        }
        if (op == 0xD8 && arith) return XI_ARITH_REG;
        if ((op == 0xDC || op == 0xDE) && arith) return XI_ARITH_STI;
#if defined(PC_CI_NATIVE_X87_COMPARE_INLINE)
        if ((op == 0xD8 || op == 0xDC) &&
            (rf == X87::OP_cmp || rf == X87::OP_cmpp)) return XI_CMP_REG;
        if (op == 0xDE && m == 0xD9) return XI_FCOMPP;
#endif
        if (op == 0xD9 && rf == 0) return XI_FLD_ST;
        if (op == 0xD9 && rf == 1) return XI_FXCH;
        if (op == 0xD9 && m == 0xE0) return XI_FCHS;
        if (op == 0xD9 && m == 0xE1) return XI_FABS;
        if (op == 0xD9 && m == 0xFA) return XI_FSQRT;
        if (op == 0xD9 && m == 0xFC) return XI_FRNDINT;
#ifdef PC_CI_NATIVE_X87_D9_SIMPLE_CONST_INLINE
        if (op == 0xD9 && m == 0xE8) return XI_FLD1;
        if (op == 0xD9 && m == 0xEE) return XI_FLDZ;
#endif
        if (op == 0xDD && rf == 2) return XI_FST_ST;
        if (op == 0xDD && rf == 3) return XI_FSTP_ST;
        return XI_NONE;
    }


    // IE when a NaN came from operands that were not NaNs, ZE when a division's divisor is zero.
    static void emit_x87_special_status(ectx &e, native_block *nb, bool wide, MIR_reg_t magnitude,
                                        MIR_reg_t a, MIR_reg_t b, MIR_reg_t divisor) {
        const auto is_double = [&](MIR_reg_t reg) {
            return MIR_reg_type(e.mc, reg, e.fi->u.func) == MIR_T_D;
        };
        MIR_label_t Lnan = e.lab(), Lraise = e.lab(), Lunmasked = e.lab(), Ldone = e.lab();
        e.e2(MIR_MOV, e.r(e.t5), e.i(0));
        // A NaN's magnitude is above infinity's.
        e.e3(MIR_SUB, e.r(e.t2), e.r(magnitude),
             e.i(wide ? 0x7FF0000000000001ll : 0x7F800001ll));
        e.e3(MIR_URSH, e.r(e.t2), e.r(e.t2), e.i(63));
        e.br(MIR_BEQ, Lnan, e.r(e.t2), e.i(0));
        if (divisor != MIR_NON_VAR) {
            const bool d = is_double(divisor);
            e.e2(d ? MIR_D2IB : MIR_F2IB, e.r(e.t2), e.r(divisor));
            e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(d ? 0x7FFFFFFFFFFFFFFFll : 0x7FFFFFFFll));
            e.br(MIR_BNE, Lraise, e.r(e.t2), e.i(0));
            e.e2(MIR_MOV, e.r(e.t5), e.i(X87::SW_ZE));
        }
        e.jmp(Lraise);
        e.place(Lnan);
        e.e3(is_double(a) ? MIR_DEQ : MIR_FEQ, e.r(e.t2), e.r(a), e.r(a)); // 1: not a NaN
        e.e3(is_double(b) ? MIR_DEQ : MIR_FEQ, e.r(e.t1), e.r(b), e.r(b));
        e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.r(e.t1));
        e.br(MIR_BEQ, Lraise, e.r(e.t2), e.i(0)); // a NaN operand propagates quietly
        e.e2(MIR_MOV, e.r(e.t5), e.i(X87::SW_IE));
        e.place(Lraise);
        e.br(MIR_BEQ, Ldone, e.r(e.t5), e.i(0));
        e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_U16, e.L->fcw, e.cpu));
        e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.r(e.t5));
        e.br(MIR_BEQ, Lunmasked, e.r(e.t2), e.i(0));
        e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_U16, e.L->fsw, e.cpu));
        e.e3(MIR_OR, e.r(e.t2), e.r(e.t2), e.r(e.t5));
        e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fsw, e.cpu), e.r(e.t2));
        e.jmp(Ldone);
        e.place(Lunmasked);
        emit_x87_ci_bail(e, nb);
        e.place(Ldone);
    }

    // A slot whose tag is special: infinity, a NaN or a subnormal.
    static void emit_x87_narrow_snan_bail(ectx &e, native_block *nb, MIR_reg_t slot) {
        MIR_label_t Ldone = e.lab();
        e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_U8, e.L->fwide, e.cpu));
        e.e3(MIR_URSH, e.r(e.t1), e.r(e.t1), e.r(slot));
        e.e3(MIR_AND, e.r(e.t1), e.r(e.t1), e.i(1));
        e.br(MIR_BNE, Ldone, e.r(e.t1), e.i(0));
        e.e3(MIR_LSH, e.r(e.t1), e.r(slot), e.i(2));
        e.e2(MIR_MOV, e.r(e.t5), e.mi(MIR_T_U32, e.L->fst_f, e.cpu, e.t1));
        e.e3(MIR_AND, e.r(e.t1), e.r(e.t5), e.i(0x7FC00000));
        e.br(MIR_BNE, Ldone, e.r(e.t1), e.i(0x7F800000)); // quiet NaN, infinity's neighbours
        e.e3(MIR_AND, e.r(e.t1), e.r(e.t5), e.i(0x003FFFFF));
        e.br(MIR_BEQ, Ldone, e.r(e.t1), e.i(0)); // infinity
        emit_x87_ci_bail(e, nb);
        e.place(Ldone);
    }

    static void emit_x87_region_snan_bail(ectx &e, native_block *nb, u32 k) {
        MIR_label_t Ldone = e.lab();
        e.e3(MIR_AND, e.r(e.t1), e.r(e.region_x87_wide), e.i(1u << k));
        e.br(MIR_BNE, Ldone, e.r(e.t1), e.i(0));
        e.e2(MIR_F2IB, e.r(e.t5), e.r(e.region_x87_payload[k]));
        e.e3(MIR_AND, e.r(e.t1), e.r(e.t5), e.i(0x7FC00000));
        e.br(MIR_BNE, Ldone, e.r(e.t1), e.i(0x7F800000));
        e.e3(MIR_AND, e.r(e.t1), e.r(e.t5), e.i(0x003FFFFF));
        e.br(MIR_BEQ, Ldone, e.r(e.t1), e.i(0));
        emit_x87_ci_bail(e, nb);
        e.place(Ldone);
    }

    static bool emit_x87_inline(ectx &e, native_block *nb, u32 kind) {
        e.x87_meta_acquire();
        const cell_t &c = e.cell();
        const u8 m = c.modrm;
        const u8 rf = static_cast<u8>((m >> 3) & 7);
        const u32 sti = m & 7;
        const u32 k0 = e.kof(0);
        const u32 ki = e.kof(static_cast<i32>(sti));
        const bool host_arithmetic =
            kind == XI_ARITH_M32 || kind == XI_ARITH_M64 || kind == XI_ARITH_I32 ||
            kind == XI_ARITH_REG || kind == XI_ARITH_STI || kind == XI_FSQRT;
        const bool host_narrowing = kind == XI_FILD64 ||
            (!e.x87_double && (kind == XI_FLD64 || kind == XI_FILD32));
        if (host_arithmetic || host_narrowing) e.ensure_x87_host_control();
        const auto tag_addr = [&](u32 k, MIR_reg_t scratch) {
            e.xslot_reg(k, scratch);
        };
        const auto tag_store = [&](u32 k, i64 v) {
            e.x87_tag_write(k, e.i(v), true);
        };
        const auto tag_copy = [&](u32 kdst, u32 ksrc) {
            e.x87_tag_read(ksrc, e.t5);
            e.x87_tag_write(kdst, e.r(e.t5), true);
        };
        const auto c1_clear = [&] { e.x87_defer_c1_clear(); };
        const auto ensure_read = [&](u32 k) {
            if (e.xs[k].res == ectx::XS_RES) return true;
            const bool refill = e.xs[k].res == ectx::XS_UNKNOWN;
            if (!refill && e.xs[k].res != ectx::XS_PIN) return false;
            MIR_label_t Lok = e.lab();
            tag_addr(k, e.t3);
            e.x87_tag_read(k, e.t0);
            e.br(MIR_BNE, Lok, e.r(e.t0), e.i(X87::TAG_empty));
            emit_x87_ci_bail(e, nb);
            e.place(Lok);
            MIR_label_t Lnot_raw = e.lab();
            e.e3(MIR_AND, e.r(e.t0), e.r(e.xraw), e.i(1u << k));
            e.br(MIR_BEQ, Lnot_raw, e.r(e.t0), e.i(0));
            emit_x87_ci_bail(e, nb);
            e.place(Lnot_raw);
            if (refill) {
                if (e.region_x87) {
                    const auto op = e.x87_double
                        ? (e.x87_float_bank ? MIR_F2D : MIR_DMOV)
                        : (e.x87_float_bank ? MIR_FMOV : MIR_D2F);
                    e.e2(op, e.r(e.xs[k].v), e.r(e.region_x87_payload[k]));
                } else {
                e.e3(MIR_LSH, e.r(e.t3), e.r(e.t3),
                     e.i(e.x87_float_bank ? 2 : 3));
                if (e.x87_double && e.x87_float_bank) {
                    e.e2(MIR_FMOV, e.r(e.f32tmp),
                         e.mi(MIR_T_F, e.L->fst_f, e.cpu, e.t3));
                    e.e2(MIR_F2D, e.r(e.xs[k].v), e.r(e.f32tmp));
                } else if (e.x87_double) {
                    e.e2(MIR_DMOV, e.r(e.xs[k].v),
                         e.mi(MIR_T_D, e.L->fst_d, e.cpu, e.t3));
                } else if (e.x87_float_bank) {
                    e.e2(MIR_FMOV, e.r(e.xs[k].v),
                         e.mi(MIR_T_F, e.L->fst_f, e.cpu, e.t3));
                } else {
                    e.e2(MIR_DMOV, e.r(e.f64tmp),
                         e.mi(MIR_T_D, e.L->fst_d, e.cpu, e.t3));
                    e.e2(MIR_D2F, e.r(e.xs[k].v), e.r(e.f64tmp));
                }
                }
            }
            e.xs[k].res = ectx::XS_RES;
            e.x87_res_count++;
            return true;
        };
#if defined(PC_CI_NATIVE_X87_COMPARE_INLINE)
        const auto ensure_nonspecial = [&](u32 k) {
            MIR_label_t Lok = e.lab();
            tag_addr(k, e.t3);
            e.x87_tag_read(k, e.t0);
            e.br(MIR_BNE, Lok, e.r(e.t0), e.i(X87::TAG_special));
            // Infinity shares TAG_special with NaNs.
            emit_x87_ci_bail(e, nb);
            e.place(Lok);
        };
#endif
        const auto note = [&](bool mem) {
            e.x87_last_opc = static_cast<u16>(e.X87_NOTE_PRESENT | ((c.opcode & 7u) << 8) | m);
            e.x87_last_eip = e.offs[e.k];
            e.x87_last_seg = mem ? static_cast<i32>(ea_seg(c)) : -1;
            if (mem) {
                e.x87_data_valid = true;
                e.x87_data_seg = static_cast<i32>(ea_seg(c));
                e.e2(MIR_MOV, e.r(e.xlea), e.r(e.tea));
            }
        };
        const auto fault_note_begin = [&] {
            e.x87_fault_opc = static_cast<u16>(e.X87_NOTE_PRESENT | ((c.opcode & 7u) << 8) | m);
            e.x87_fault_eip = e.offs[e.k];
            e.x87_fault_seg = static_cast<i32>(ea_seg(c));
            e.x87_fault_ea = e.tea;
        };
        const auto fault_note_end = [&] {
            e.x87_fault_opc = 0;
            e.x87_fault_eip = 0;
            e.x87_fault_seg = -1;
            e.x87_fault_ea = {};
        };
        const auto commit_result = [&](u32 k, const std::function<void()> &special = {}) {
            e.e2(e.x87_double ? MIR_D2IB : MIR_F2IB, e.r(e.t2), e.r(e.fvt));
            MIR_label_t Lz = e.lab(), Lsp = e.lab(), Ld = e.lab();
            e.e3(MIR_AND, e.r(e.t3), e.r(e.t2),
                 e.i(e.x87_double ? 0x7FFFFFFFFFFFFFFFll : 0x7FFFFFFFll));
            e.br(MIR_BEQ, Lz, e.r(e.t3), e.i(0));
            const i64 exponent = e.x87_double ? 0x7FF0000000000000ll : 0x7F800000ll;
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t3), e.i(exponent));
            e.br(MIR_BEQ, Lsp, e.r(e.t0), e.i(0)); // subnormal
            e.br(MIR_BEQ, Lsp, e.r(e.t0), e.i(exponent)); // infinity or NaN
            e.e2(e.xmov(), e.r(e.xs[k].v), e.r(e.fvt));
            e.xs[k].dirty = true;
            tag_store(k, X87::TAG_valid);
            e.jmp(Ld);
            e.place(Lsp);
            if (special) {
                special();
                e.e2(e.xmov(), e.r(e.xs[k].v), e.r(e.fvt));
                e.xs[k].dirty = true;
                if (!e.x87_double) { // an FP32 subnormal is normal
                    MIR_label_t Linf_nan = e.lab();
                    e.e3(MIR_AND, e.r(e.t0), e.r(e.t3), e.i(exponent));
                    e.br(MIR_BNE, Linf_nan, e.r(e.t0), e.i(0));
                    tag_store(k, X87::TAG_valid);
                    e.jmp(Ld);
                    e.place(Linf_nan);
                }
                tag_store(k, X87::TAG_special);
                e.jmp(Ld);
            } else {
                emit_x87_ci_bail(e, nb);
            }
            e.place(Lz);
            e.e2(e.xmov(), e.r(e.xs[k].v), e.r(e.fvt));
            e.xs[k].dirty = true;
            tag_store(k, X87::TAG_zero);
            e.place(Ld);
        };
        switch (kind) {
            case XI_FLD32: case XI_FLD64: case XI_FILD32: case XI_FILD64: case XI_FLD_ST:
#ifdef PC_CI_NATIVE_X87_D9_SIMPLE_CONST_INLINE
            case XI_FLD1: case XI_FLDZ:
#endif
                break;
            case XI_FXCH: case XI_ARITH_REG: case XI_ARITH_STI:
#if defined(PC_CI_NATIVE_X87_COMPARE_INLINE)
            case XI_CMP_REG: case XI_FCOMPP:
#endif
                if (!ensure_read(ki)) return false;
                [[fallthrough]];
            default:
                if (!ensure_read(k0)) return false;
        }
        switch (kind) {
            case XI_FLD32: case XI_FLD64: case XI_FILD32: case XI_FILD64: case XI_FLD_ST:
#ifdef PC_CI_NATIVE_X87_D9_SIMPLE_CONST_INLINE
            case XI_FLD1: case XI_FLDZ:
#endif
            {
                const u32 kt = e.kof(-1);
                if (e.xs[kt].res == ectx::XS_RES) return false;
                if (kind == XI_FLD_ST && !ensure_read(ki)) return false;
                if (e.xs[kt].res == ectx::XS_UNKNOWN || e.xs[kt].res == ectx::XS_PIN) {
                    // A push may only overwrite empty.
                    MIR_label_t Lgo = e.lab();
                    tag_addr(kt, e.t3);
                    e.x87_tag_read(kt, e.t0);
                    e.br(MIR_BEQ, Lgo, e.r(e.t0), e.i(X87::TAG_empty));
                    emit_x87_ci_bail(e, nb);
                    e.place(Lgo);
                }
                if (kind == XI_FLD32) {
                    const u32 seg = ea_seg(c);
                    e.stage_cyc_extra = 10;
                    emit_ea(e, c);
                    fault_note_begin();
                    mem_read(e, seg, e.tea, 4, e.t2, SK_CACHED);
                    fault_note_end();
                    e.stage_cyc_extra = 0;
                    note(true);
                    if (e.x87_double) {
                        e.e2(MIR_I2FB, e.r(e.f32tmp), e.r(e.t2));
                        e.e2(MIR_F2D, e.r(e.xs[kt].v), e.r(e.f32tmp));
                    } else {
                        e.e2(MIR_I2FB, e.r(e.xs[kt].v), e.r(e.t2));
                    }
                    MIR_label_t Lz = e.lab(), Lden = e.lab(), Ldone = e.lab();
                    e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(0x7FFFFFFF));
                    e.br(MIR_BEQ, Lz, e.r(e.t2), e.i(0));
                    e.e3(MIR_AND, e.r(e.t0), e.r(e.t2), e.i(0x7F800000));
                    e.br(MIR_BEQ, Lden, e.r(e.t0), e.i(0));
                    MIR_label_t Lspl = e.lab();
                    e.br(MIR_BEQ, Lspl, e.r(e.t0), e.i(0x7F800000));
                    tag_store(kt, X87::TAG_valid);
                    e.jmp(Ldone);
                    e.place(Lspl);
                    {
                        tag_store(kt, X87::TAG_special);
                        e.jmp(Ldone);
                    }
                    e.place(Lden); // denormal source: DE flag
                    e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U16, e.L->fsw, e.cpu));
                    e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.i(0x0002));
                    e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fsw, e.cpu), e.r(e.t5));
                    tag_store(kt, X87::TAG_valid);
                    e.jmp(Ldone);
                    e.place(Lz);
                    tag_store(kt, X87::TAG_zero);
                    e.place(Ldone);
                } else if (kind == XI_FLD64) {
                    const u32 seg = ea_seg(c);
                    e.stage_cyc_extra = 10;
                    emit_ea(e, c);
                    fault_note_begin();
                    mem_read(e, seg, e.tea, 8, e.t2, SK_CACHED);
                    fault_note_end();
                    e.stage_cyc_extra = 0;
                    note(true);

                    e.e2(MIR_I2DB, e.r(e.f64tmp), e.r(e.t2));
                    if (e.x87_double)
                        e.e2(MIR_DMOV, e.r(e.xs[kt].v), e.r(e.f64tmp));
                    else
                        e.e2(MIR_D2F, e.r(e.xs[kt].v), e.r(e.f64tmp));

                    // A binary64 denormal also raises the source-denormal flag.
                    MIR_label_t Lzero = e.lab(), Lexpzero = e.lab(), Lspecial = e.lab();
                    MIR_label_t Ldone = e.lab();
                    e.e3(MIR_AND, e.r(e.t3), e.r(e.t2),
                         e.i(0x7FFFFFFFFFFFFFFFll));
                    e.br(MIR_BEQ, Lzero, e.r(e.t3), e.i(0));
                    e.e3(MIR_AND, e.r(e.t0), e.r(e.t3),
                         e.i(0x7FF0000000000000ll));
                    e.br(MIR_BEQ, Lexpzero, e.r(e.t0), e.i(0));
                    e.br(MIR_BEQ, Lspecial, e.r(e.t0),
                         e.i(0x7FF0000000000000ll));
                    tag_store(kt, X87::TAG_valid);
                    e.jmp(Ldone);
                    e.place(Lexpzero);
                    e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U16, e.L->fsw, e.cpu));
                    e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.i(X87::SW_DE));
                    e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fsw, e.cpu), e.r(e.t5));
                    tag_store(kt, X87::TAG_special);
                    e.jmp(Ldone);
                    e.place(Lspecial);
                    tag_store(kt, X87::TAG_special);
                    e.jmp(Ldone);
                    e.place(Lzero);
                    tag_store(kt, X87::TAG_zero);
                    e.place(Ldone);
                } else if (kind == XI_FILD32) {
                    const u32 seg = ea_seg(c);
                    e.stage_cyc_extra = 10;
                    emit_ea(e, c);
                    fault_note_begin();
                    mem_read(e, seg, e.tea, 4, e.t2, SK_CACHED);
                    fault_note_end();
                    e.stage_cyc_extra = 0;
                    note(true);
                    e.e2(MIR_EXT32, e.r(e.t2), e.r(e.t2));
                    e.e2(e.x87_double ? MIR_I2D : MIR_I2F,
                         e.r(e.xs[kt].v), e.r(e.t2));
                    MIR_label_t Lnonzero = e.lab(), Ldone = e.lab();
                    e.br(MIR_BNE, Lnonzero, e.r(e.t2), e.i(0));
                    tag_store(kt, X87::TAG_zero);
                    e.jmp(Ldone);
                    e.place(Lnonzero);
                    tag_store(kt, X87::TAG_valid);
                    e.place(Ldone);
                } else if (kind == XI_FILD64) {
                    const u32 seg = ea_seg(c);
                    e.stage_cyc_extra = 10;
                    emit_ea(e, c);
                    fault_note_begin();
                    mem_read(e, seg, e.tea, 8, e.t2, SK_CACHED);
                    e.e2(MIR_MOV, e.r(e.oa), e.r(e.t2));
                    fault_note_end();
                    e.stage_cyc_extra = 0;
                    note(true);
                    e.e2(e.x87_double ? MIR_I2D : MIR_I2F,
                         e.r(e.xs[kt].v), e.r(e.oa));
                    MIR_label_t Lnonzero = e.lab(), Ldone = e.lab();
                    e.br(MIR_BNE, Lnonzero, e.r(e.oa), e.i(0));
                    tag_store(kt, X87::TAG_zero);
                    e.jmp(Ldone);
                    e.place(Lnonzero);
                    tag_store(kt, X87::TAG_valid);
                    e.place(Ldone);
                } else if (kind == XI_FLD_ST) {
                    note(false);
                    e.e2(e.xmov(), e.r(e.xs[kt].v), e.r(e.xs[ki].v));
                    tag_copy(kt, ki);
#ifdef PC_CI_NATIVE_X87_D9_SIMPLE_CONST_INLINE
                } else { // FLD1/FLDZ: exact in every RC/precision
                    note(false);
                    const bool one = kind == XI_FLD1;
                    if (e.x87_double) {
                        e.e2(MIR_MOV, e.r(e.t2),
                             e.i(one ? static_cast<i64>(0x3FF0000000000000ull) : 0));
                        e.e2(MIR_I2DB, e.r(e.xs[kt].v), e.r(e.t2));
                    } else {
                        e.e2(MIR_MOV, e.r(e.t2), e.i(one ? 0x3F800000 : 0));
                        e.e2(MIR_I2FB, e.r(e.xs[kt].v), e.r(e.t2));
                    }
                    tag_store(kt, one ? X87::TAG_valid : X87::TAG_zero);
#endif
                }
                if (e.xs[kt].res != ectx::XS_GHOST) e.x87_res_count++;
                e.xs[kt].res = ectx::XS_RES;
                e.xs[kt].dirty = true;
                e.xu++;
                c1_clear(); // every load: C1 = 0 without a stack overflow
                return true;
            }
            case XI_FST32: case XI_FSTP32: {
                // Conversion can raise PE/OE/UE and set C1.
                if (e.x87_double) return false;
                const u32 seg = ea_seg(c);
                e.stage_cyc_extra = 10;
                emit_ea(e, c);
                fault_note_begin();
                mem_write_f32(e, seg, e.tea, e.xs[k0].v, SK_CACHED);
                fault_note_end();
                e.stage_cyc_extra = 0;
                note(true);
                c1_clear();
                if (kind == XI_FSTP32) {
                    tag_store(k0, X87::TAG_empty);
                    e.xs[k0].res = ectx::XS_GHOST;
                    e.xu--;
                }
                return true;
            }
            case XI_FST64: case XI_FSTP64: {
                const u32 seg = ea_seg(c);
                e.stage_cyc_extra = 10;
                emit_ea(e, c);
                fault_note_begin();
                mem_write_resolve(e, seg, e.tea, 8);
                fault_note_end();

                if (e.x87_double) {
                    e.e2(MIR_D2IB, e.r(e.ores), e.r(e.xs[k0].v));
                } else {
                    e.e2(MIR_F2D, e.r(e.f64tmp), e.r(e.xs[k0].v));
                    e.e2(MIR_D2IB, e.r(e.ores), e.r(e.f64tmp));
                }
                note(true);
                c1_clear();
                mem_write_commit(e, 8, e.ores);
                if (kind == XI_FSTP64) {
                    tag_store(k0, X87::TAG_empty);
                    e.xs[k0].res = ectx::XS_GHOST;
                    e.xu--;
                }
                e.stage_cyc_extra = 0;
                return true;
            }
            case XI_FISTP64: {
                const u32 seg = ea_seg(c);
                e.stage_cyc_extra = 10;
                emit_ea(e, c);
                fault_note_begin();
                mem_write_resolve(e, seg, e.tea, 8);
                fault_note_end();

                // TAG_special covers infinities, NaNs, and denormals.
                MIR_label_t Lfinite = e.lab();
                tag_addr(k0, e.t3);
                e.x87_tag_read(k0, e.t0);
                MIR_label_t Lnonempty = e.lab();
                e.br(MIR_BNE, Lnonempty, e.r(e.t0), e.i(X87::TAG_empty));
#if defined(PC_CI_RUNTIME_PROFILES)
                e.stats_bump(&e.st->fistp64_bail_empty);
#endif
                emit_x87_ci_bail(e, nb);
                e.place(Lnonempty);
                e.br(MIR_BNE, Lfinite, e.r(e.t0), e.i(X87::TAG_special));
#if defined(PC_CI_RUNTIME_PROFILES)
                e.stats_bump(&e.st->fistp64_bail_special);
#endif
                emit_x87_ci_bail(e, nb);
                e.place(Lfinite);

                const MIR_reg_t bound = e.x87_double ? e.f64tmp : e.f32tmp;
                const auto load_bound = [&](i64 bits) {
                    e.e2(MIR_MOV, e.r(e.t2), e.i(bits));
                    e.e2(e.x87_double ? MIR_I2DB : MIR_I2FB,
                         e.r(bound), e.r(e.t2));
                };
                MIR_label_t Llow_ok = e.lab(), Lhigh_ok = e.lab();
                load_bound(e.x87_double ? static_cast<i64>(0xC3E0000000000000ull)
                                        : static_cast<i64>(0xDF000000u));
                e.e3(e.xlt(), e.r(e.t0), e.r(e.xs[k0].v), e.r(bound));
                e.br(MIR_BEQ, Llow_ok, e.r(e.t0), e.i(0));
#if defined(PC_CI_RUNTIME_PROFILES)
                e.stats_bump(&e.st->fistp64_bail_low);
#endif
                emit_x87_ci_bail(e, nb);
                e.place(Llow_ok);
                load_bound(e.x87_double ? static_cast<i64>(0x43E0000000000000ull)
                                        : static_cast<i64>(0x5F000000u));
                e.e3(e.xlt(), e.r(e.t0), e.r(e.xs[k0].v), e.r(bound));
                e.br(MIR_BNE, Lhigh_ok, e.r(e.t0), e.i(0));
#if defined(PC_CI_RUNTIME_PROFILES)
                e.stats_bump(&e.st->fistp64_bail_high);
#endif
                emit_x87_ci_bail(e, nb);
                e.place(Lhigh_ok);

                const auto xi2f = e.x87_double ? MIR_I2D : MIR_I2F;
                e.e2(e.x87_double ? MIR_D2I : MIR_F2I, e.r(e.ores), e.r(e.xs[k0].v));
                e.e2(xi2f, e.r(e.fvu), e.r(e.ores));
                e.e3(e.xeq(), e.r(e.t0), e.r(e.xs[k0].v), e.r(e.fvu));
                MIR_label_t Lexact = e.lab(), Lnearest = e.lab(), Ldown = e.lab();
                MIR_label_t Lup = e.lab(), Lrounded = e.lab();
                e.br(MIR_BNE, Lexact, e.r(e.t0), e.i(0));
                e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_U16, e.L->fcw, e.cpu));
                e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(0x0C00));
                e.br(MIR_BEQ, Lnearest, e.r(e.t3), e.i(0));
                e.br(MIR_BEQ, Ldown, e.r(e.t3), e.i(0x0400));
                e.br(MIR_BEQ, Lup, e.r(e.t3), e.i(0x0800));
                e.jmp(Lrounded); // RC=chop

                e.place(Ldown);
                e.e3(e.xlt(), e.r(e.t0), e.r(e.xs[k0].v), e.r(e.fvu));
                e.br(MIR_BEQ, Lrounded, e.r(e.t0), e.i(0));
                e.e3(MIR_SUB, e.r(e.ores), e.r(e.ores), e.i(1));
                e.jmp(Lrounded);

                e.place(Lup);
                e.e3(e.xlt(), e.r(e.t0), e.r(e.fvu), e.r(e.xs[k0].v));
                e.br(MIR_BEQ, Lrounded, e.r(e.t0), e.i(0));
                e.e3(MIR_ADD, e.r(e.ores), e.r(e.ores), e.i(1));
                e.jmp(Lrounded);

                e.place(Lnearest);
                load_bound(e.x87_double ? static_cast<i64>(0x3FE0000000000000ull) // 0.5
                                        : static_cast<i64>(0x3F000000u));
                MIR_label_t Lnearest_neg = e.lab(), Lnearest_test = e.lab();
                MIR_label_t Lnearest_adjust = e.lab(), Lnearest_inc = e.lab();
                e.e3(e.xlt(), e.r(e.t0), e.r(e.xs[k0].v), e.r(e.fvu));
                e.br(MIR_BNE, Lnearest_neg, e.r(e.t0), e.i(0));
                e.e3(e.xsub(), e.r(e.fvt), e.r(e.xs[k0].v), e.r(e.fvu));
                e.jmp(Lnearest_test);
                e.place(Lnearest_neg);
                e.e3(e.xsub(), e.r(e.fvt), e.r(e.fvu), e.r(e.xs[k0].v));
                e.place(Lnearest_test);
                e.e3(e.xlt(), e.r(e.t0), e.r(bound), e.r(e.fvt));
                e.br(MIR_BNE, Lnearest_adjust, e.r(e.t0), e.i(0));
                e.e3(e.xeq(), e.r(e.t0), e.r(bound), e.r(e.fvt));
                e.br(MIR_BEQ, Lrounded, e.r(e.t0), e.i(0));
                e.e3(MIR_AND, e.r(e.t0), e.r(e.ores), e.i(1));
                e.br(MIR_BEQ, Lrounded, e.r(e.t0), e.i(0));
                e.place(Lnearest_adjust);
                e.e3(e.xlt(), e.r(e.t0), e.r(e.xs[k0].v), e.r(e.fvu));
                e.br(MIR_BEQ, Lnearest_inc, e.r(e.t0), e.i(0));
                e.e3(MIR_SUB, e.r(e.ores), e.r(e.ores), e.i(1));
                e.jmp(Lrounded);
                e.place(Lnearest_inc);
                e.e3(MIR_ADD, e.r(e.ores), e.r(e.ores), e.i(1));

                // Inexact: PE latches. C1 reports the numerical rounding direction, not whether
                // RC itself was "up": chop of a negative fraction moves toward zero and therefore
                // rounds upward (for example, -4.75 -> -4).
                e.place(Lrounded);
                e.e2(xi2f, e.r(e.fvt), e.r(e.ores));
                e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U16, e.L->fsw, e.cpu));
                e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.i(~static_cast<i64>(X87::SW_C1)));
                e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.i(X87::SW_PE));
                e.e3(e.xlt(), e.r(e.t0), e.r(e.xs[k0].v), e.r(e.fvt));
                MIR_label_t Lstatus = e.lab();
                e.br(MIR_BEQ, Lstatus, e.r(e.t0), e.i(0));
                e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.i(X87::SW_C1));
                e.jmp(Lstatus);

                e.place(Lexact);
                e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U16, e.L->fsw, e.cpu));
                e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.i(~static_cast<i64>(X87::SW_C1)));
                e.place(Lstatus);
                e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fsw, e.cpu), e.r(e.t5));
                e.x87_c1_pending = false;

                note(true);
                mem_write_commit(e, 8, e.ores);
                tag_store(k0, X87::TAG_empty);
                e.xs[k0].res = ectx::XS_GHOST;
                e.xu--;
                e.stage_cyc_extra = 0;
                return true;
            }
            case XI_FIST32: case XI_FISTP32: {
                if (e.x87_double) return false;
                const u32 seg = ea_seg(c);
                e.stage_cyc_extra = 10;
                emit_ea(e, c);
                fault_note_begin();
                mem_write_resolve(e, seg, e.tea, 4);
                fault_note_end();

                tag_addr(k0, e.t3);
                e.x87_tag_read(k0, e.t0);
                MIR_label_t Lnonempty = e.lab(), Lfinite = e.lab();
                e.br(MIR_BNE, Lnonempty, e.r(e.t0), e.i(X87::TAG_empty));
                emit_x87_ci_bail(e, nb);
                e.place(Lnonempty);
                e.br(MIR_BNE, Lfinite, e.r(e.t0), e.i(X87::TAG_special));
                emit_x87_ci_bail(e, nb);
                e.place(Lfinite);

                const auto load_bound = [&](i64 bits) {
                    e.e2(MIR_MOV, e.r(e.t2), e.i(bits));
                    e.e2(MIR_I2FB, e.r(e.f32tmp), e.r(e.t2));
                };
                MIR_label_t Llow_ok = e.lab(), Lhigh_ok = e.lab();
                load_bound(0xCF000000u); // -2^31
                e.e3(MIR_FLT, e.r(e.t0), e.r(e.xs[k0].v), e.r(e.f32tmp));
                e.br(MIR_BEQ, Llow_ok, e.r(e.t0), e.i(0));
                emit_x87_ci_bail(e, nb);
                e.place(Llow_ok);
                load_bound(0x4F000000u); // +2^31 (exclusive)
                e.e3(MIR_FLT, e.r(e.t0), e.r(e.xs[k0].v), e.r(e.f32tmp));
                e.br(MIR_BNE, Lhigh_ok, e.r(e.t0), e.i(0));
                emit_x87_ci_bail(e, nb);
                e.place(Lhigh_ok);

                e.e2(MIR_F2I, e.r(e.ores), e.r(e.xs[k0].v));
                e.e2(MIR_I2F, e.r(e.fvu), e.r(e.ores));
                e.e3(MIR_FEQ, e.r(e.t0), e.r(e.xs[k0].v), e.r(e.fvu));
                MIR_label_t Lexact = e.lab(), Lnearest = e.lab(), Ldown = e.lab();
                MIR_label_t Lup = e.lab(), Lrounded = e.lab();
                e.br(MIR_BNE, Lexact, e.r(e.t0), e.i(0));

                e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_U16, e.L->fcw, e.cpu));
                e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(0x0C00));
                e.br(MIR_BEQ, Lnearest, e.r(e.t3), e.i(0));
                e.br(MIR_BEQ, Ldown, e.r(e.t3), e.i(0x0400));
                e.br(MIR_BEQ, Lup, e.r(e.t3), e.i(0x0800));
                e.jmp(Lrounded); // RC=chop

                e.place(Ldown);
                e.e3(MIR_FLT, e.r(e.t0), e.r(e.xs[k0].v), e.r(e.fvu));
                e.br(MIR_BEQ, Lrounded, e.r(e.t0), e.i(0));
                e.e3(MIR_SUB, e.r(e.ores), e.r(e.ores), e.i(1));
                e.jmp(Lrounded);

                e.place(Lup);
                e.e3(MIR_FLT, e.r(e.t0), e.r(e.fvu), e.r(e.xs[k0].v));
                e.br(MIR_BEQ, Lrounded, e.r(e.t0), e.i(0));
                e.e3(MIR_ADD, e.r(e.ores), e.r(e.ores), e.i(1));
                e.jmp(Lrounded);

                e.place(Lnearest);
                load_bound(0x3F000000u); // 0.5f
                MIR_label_t Lnearest_neg = e.lab(), Lnearest_test = e.lab();
                MIR_label_t Lnearest_adjust = e.lab();
                e.e3(MIR_FLT, e.r(e.t0), e.r(e.xs[k0].v), e.r(e.fvu));
                e.br(MIR_BNE, Lnearest_neg, e.r(e.t0), e.i(0));
                e.e3(MIR_FSUB, e.r(e.fvt), e.r(e.xs[k0].v), e.r(e.fvu));
                e.jmp(Lnearest_test);
                e.place(Lnearest_neg);
                e.e3(MIR_FSUB, e.r(e.fvt), e.r(e.fvu), e.r(e.xs[k0].v));
                e.place(Lnearest_test);
                e.e3(MIR_FLT, e.r(e.t0), e.r(e.f32tmp), e.r(e.fvt));
                e.br(MIR_BNE, Lnearest_adjust, e.r(e.t0), e.i(0));
                e.e3(MIR_FEQ, e.r(e.t0), e.r(e.f32tmp), e.r(e.fvt));
                e.br(MIR_BEQ, Lrounded, e.r(e.t0), e.i(0));
                e.e3(MIR_AND, e.r(e.t0), e.r(e.ores), e.i(1));
                e.br(MIR_BEQ, Lrounded, e.r(e.t0), e.i(0));
                e.place(Lnearest_adjust);
                e.e3(MIR_FLT, e.r(e.t0), e.r(e.xs[k0].v), e.r(e.fvu));
                MIR_label_t Lnearest_inc = e.lab();
                e.br(MIR_BEQ, Lnearest_inc, e.r(e.t0), e.i(0));
                e.e3(MIR_SUB, e.r(e.ores), e.r(e.ores), e.i(1));
                e.jmp(Lrounded);
                e.place(Lnearest_inc);
                e.e3(MIR_ADD, e.r(e.ores), e.r(e.ores), e.i(1));

                e.place(Lrounded);
                e.e2(MIR_I2F, e.r(e.fvt), e.r(e.ores));
                e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U16, e.L->fsw, e.cpu));
                e.e3(MIR_AND, e.r(e.t5), e.r(e.t5),
                     e.i(~static_cast<i64>(X87::SW_C1)));
                e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.i(X87::SW_PE));
                e.e3(MIR_FLT, e.r(e.t0), e.r(e.xs[k0].v), e.r(e.fvt));
                MIR_label_t Lstatus = e.lab();
                e.br(MIR_BEQ, Lstatus, e.r(e.t0), e.i(0));
                e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.i(X87::SW_C1));
                e.jmp(Lstatus);

                e.place(Lexact);
                e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U16, e.L->fsw, e.cpu));
                e.e3(MIR_AND, e.r(e.t5), e.r(e.t5),
                     e.i(~static_cast<i64>(X87::SW_C1)));
                e.place(Lstatus);
                e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fsw, e.cpu), e.r(e.t5));
                e.x87_c1_pending = false;

                note(true);
                mem_write_commit(e, 4, e.ores);
                if (kind == XI_FISTP32) {
                    tag_store(k0, X87::TAG_empty);
                    e.xs[k0].res = ectx::XS_GHOST;
                    e.xu--;
                }
                e.stage_cyc_extra = 0;
                return true;
            }
            case XI_FRNDINT: {
#if !defined(__aarch64__)
                return false;
#else
                // The four guest RC values map directly onto AArch64's explicit-direction FRINT instructions.
                if (e.x87_double) return false;

                tag_addr(k0, e.t3);
                e.x87_tag_read(k0, e.t0);
                MIR_label_t Lfinite = e.lab();
                e.br(MIR_BNE, Lfinite, e.r(e.t0), e.i(X87::TAG_special));
                emit_x87_ci_bail(e, nb);
                e.place(Lfinite);

                MIR_label_t Lnearest = e.lab(), Ldown = e.lab(), Lup = e.lab();
                MIR_label_t Lchop = e.lab(), Lrounded = e.lab();
                e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_U16, e.L->fcw, e.cpu));
                e.e3(MIR_URSH, e.r(e.t2), e.r(e.t2), e.i(10));
                e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(3));
                e.br(MIR_BEQ, Lnearest, e.r(e.t2), e.i(0));
                e.br(MIR_BEQ, Ldown, e.r(e.t2), e.i(1));
                e.br(MIR_BEQ, Lup, e.r(e.t2), e.i(2));
                e.jmp(Lchop);
                e.place(Lnearest);
                e.e2(MIR_FROUNDN, e.r(e.fvt), e.r(e.xs[k0].v));
                e.jmp(Lrounded);
                e.place(Ldown);
                e.e2(MIR_FROUNDM, e.r(e.fvt), e.r(e.xs[k0].v));
                e.jmp(Lrounded);
                e.place(Lup);
                e.e2(MIR_FROUNDP, e.r(e.fvt), e.r(e.xs[k0].v));
                e.jmp(Lrounded);
                e.place(Lchop);
                e.e2(MIR_FROUNDZ, e.r(e.fvt), e.r(e.xs[k0].v));
                e.place(Lrounded);

                // FRNDINT's sticky PE/new-C1 rule.
                e.e2(MIR_F2IB, e.r(e.t2), e.r(e.fvt));
                e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(0x7FFFFFFF));
                MIR_label_t Lnonzero = e.lab(), Ltagged = e.lab();
                e.br(MIR_BNE, Lnonzero, e.r(e.t2), e.i(0));
                tag_store(k0, X87::TAG_zero);
                e.jmp(Ltagged);
                e.place(Lnonzero);
                tag_store(k0, X87::TAG_valid);
                e.place(Ltagged);

                e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U16, e.L->fsw, e.cpu));
                e.e3(MIR_AND, e.r(e.t5), e.r(e.t5),
                     e.i(~static_cast<i64>(X87::SW_C1)));
                e.e3(MIR_FEQ, e.r(e.t0), e.r(e.xs[k0].v), e.r(e.fvt));
                MIR_label_t Lcommit = e.lab();
                e.br(MIR_BNE, Lcommit, e.r(e.t0), e.i(0));
                e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.i(X87::SW_PE));
                e.e3(MIR_FLT, e.r(e.t0), e.r(e.xs[k0].v), e.r(e.fvt));
                e.br(MIR_BEQ, Lcommit, e.r(e.t0), e.i(0));
                e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.i(X87::SW_C1));
                e.place(Lcommit);
                e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fsw, e.cpu), e.r(e.t5));
                e.x87_c1_pending = false;
                e.e2(MIR_FMOV, e.r(e.xs[k0].v), e.r(e.fvt));
                e.xs[k0].dirty = true;
                note(false);
                return true;
#endif
            }
            case XI_FST_ST: case XI_FSTP_ST: {
                note(false);
                if (ki != k0) {
                    if (e.xs[ki].res != ectx::XS_RES) {
                        if (e.xs[ki].res != ectx::XS_GHOST) e.x87_res_count++;
                        e.xs[ki].res = ectx::XS_RES;
                    }
                    e.e2(e.xmov(), e.r(e.xs[ki].v), e.r(e.xs[k0].v));
                    e.xs[ki].dirty = true;
                    tag_copy(ki, k0);
                }
                if (kind == XI_FSTP_ST) {
                    tag_store(k0, X87::TAG_empty);
                    e.xs[k0].res = ectx::XS_GHOST;
                    e.xu--;
                }
                c1_clear(); // a register store rounds nothing: C1 = 0
                return true;
            }
            case XI_FXCH: {
                note(false);
                std::swap(e.xs[k0].v, e.xs[ki].v);
                std::swap(e.xs[k0].pin, e.xs[ki].pin);
                e.xs[k0].dirty = e.xs[ki].dirty = true;
                tag_addr(k0, e.t3);
                e.x87_tag_read(k0, e.t2);
                tag_addr(ki, e.t4);
                e.x87_tag_read(ki, e.t5);
                e.x87_tag_write(k0, e.r(e.t5));
                e.x87_tag_write(ki, e.r(e.t2));
                e.x87_swap_mmx_payload(k0, ki);
                c1_clear();
                return true;
            }
            case XI_FCHS: case XI_FABS: {
                if (!e.x87_double) {
                    // A special ST0 changes sign exactly.
                    MIR_label_t Lok = e.lab();
                    tag_addr(k0, e.t3);
                    e.x87_tag_read(k0, e.t0);
                    e.br(MIR_BNE, Lok, e.r(e.t0), e.i(X87::TAG_special));
                    e.e2(MIR_F2IB, e.r(e.t2), e.r(e.xs[k0].v));
                    e.e3(MIR_AND, e.r(e.t0), e.r(e.t2), e.i(0x7FC00000));
                    e.br(MIR_BNE, Lok, e.r(e.t0), e.i(0x7F800000));
                    e.e3(MIR_AND, e.r(e.t0), e.r(e.t2), e.i(0x003FFFFF));
                    e.br(MIR_BEQ, Lok, e.r(e.t0), e.i(0));
                    emit_x87_ci_bail(e, nb);
                    e.place(Lok);
                }
                note(false);
                if (e.x87_double) {
                    e.e2(MIR_D2IB, e.r(e.t2), e.r(e.xs[k0].v));
                    if (kind == XI_FCHS)
                        e.e3(MIR_XOR, e.r(e.t2), e.r(e.t2),
                             e.i(static_cast<i64>(0x8000000000000000ull)));
                    else
                        e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(0x7FFFFFFFFFFFFFFFll));
                    e.e2(MIR_I2DB, e.r(e.xs[k0].v), e.r(e.t2));
                } else {
                    e.e2(MIR_F2IB, e.r(e.t2), e.r(e.xs[k0].v));
                    if (kind == XI_FCHS)
                        e.e3(MIR_XOR, e.r(e.t2), e.r(e.t2), e.i(0x80000000ll));
                    else
                        e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(0x7FFFFFFF));
                    e.e2(MIR_I2FB, e.r(e.xs[k0].v), e.r(e.t2));
                }
                e.xs[k0].dirty = true;
                c1_clear(); // sign ops set C1 = 0 and keep the tag (±zero stays zero)
                return true;
            }
            case XI_FSQRT: {
                e.e2(e.xsqrt(), e.r(e.fvt), e.r(e.xs[k0].v));
                commit_result(k0);
                note(false);
                c1_clear();
                return true;
            }
#if defined(PC_CI_NATIVE_X87_COMPARE_INLINE)
            case XI_CMP_M32: case XI_CMP_M64: case XI_CMP_REG: case XI_FCOMPP: {
                // x87 condition codes are C3=equality, C0=less-than, C2=unordered, C1=0.
                const bool mem32 = kind == XI_CMP_M32;
                const bool mem64 = kind == XI_CMP_M64;
                const bool fcompp = kind == XI_FCOMPP;
                const u32 kb = fcompp ? e.kof(1) : ki;
                MIR_reg_t fa = e.xs[k0].v, fb = e.xs[kb].v;
                if (kind == XI_CMP_REG || fcompp) {
                    ensure_nonspecial(k0);
                    ensure_nonspecial(kb);
                } else {
                    ensure_nonspecial(k0);
                    const u32 seg = ea_seg(c);
                    e.stage_cyc_extra = 10;
                    emit_ea(e, c);
                    fault_note_begin();
                    if (mem32) {
                        mem_read(e, seg, e.tea, 4, e.t2, SK_CACHED);
                    } else {
                        mem_read(e, seg, e.tea, 8, e.t2, SK_CACHED);
                    }
                    fault_note_end();
                    e.stage_cyc_extra = 0;

                    // Any exponent-all-ones input may be NaN.
                    MIR_label_t Lfinite = e.lab();
                    const i64 exp_mask = mem32 ? 0x7F800000ll : 0x7FF0000000000000ll;
                    e.e3(MIR_AND, e.r(e.t3), e.r(e.t2), e.i(exp_mask));
                    e.br(MIR_BNE, Lfinite, e.r(e.t3), e.i(exp_mask));
                    emit_x87_ci_bail(e, nb);
                    e.place(Lfinite);

                    if (mem32) {
                        if (e.x87_double) {
                            e.e2(MIR_I2FB, e.r(e.f32tmp), e.r(e.t2));
                            e.e2(MIR_F2D, e.r(e.fvu), e.r(e.f32tmp));
                        } else {
                            e.e2(MIR_I2FB, e.r(e.fvu), e.r(e.t2));
                        }
                        fb = e.fvu;
                    } else {
                        e.e2(MIR_I2DB, e.r(e.f64tmp), e.r(e.t2));
                        fb = e.f64tmp;
                        if (!e.x87_double) {
                            e.e2(MIR_F2D, e.r(e.f64cmp), e.r(e.xs[k0].v));
                            fa = e.f64cmp;
                        }
                    }
                    note(true);

                    // A denormal source raises DE, architecturally visible in SW.
                    MIR_label_t Lnot_denorm = e.lab();
                    const i64 abs_mask = mem32 ? 0x7FFFFFFFll : 0x7FFFFFFFFFFFFFFFll;
                    e.e3(MIR_AND, e.r(e.t3), e.r(e.t2), e.i(abs_mask));
                    e.br(MIR_BEQ, Lnot_denorm, e.r(e.t3), e.i(0));
                    e.e3(MIR_AND, e.r(e.t0), e.r(e.t3), e.i(exp_mask));
                    e.br(MIR_BNE, Lnot_denorm, e.r(e.t0), e.i(0));
                    e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U16, e.L->fsw, e.cpu));
                    e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.i(X87::SW_DE));
                    e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fsw, e.cpu), e.r(e.t5));
                    e.place(Lnot_denorm);
                }

                const bool cmp_double = e.x87_double || mem64;
                e.emit_x87_comparison(cmp_double, fa, fb, true);
                e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U16, e.L->fsw, e.cpu));
                e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.i(~0x4700ll));
                e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.r(e.t0));
                e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fsw, e.cpu), e.r(e.t5));
                if (!mem32 && !mem64) note(false);

                const u32 pops = fcompp ? 2 : rf == X87::OP_cmpp ? 1 : 0;
                for (u32 n = 0; n < pops; n++) {
                    const u32 kp = (k0 + n) & 7;
                    tag_store(kp, X87::TAG_empty);
                    e.xs[kp].res = ectx::XS_GHOST;
                }
                e.xu -= static_cast<i32>(pops);
                return true;
            }
#endif
            case XI_ARITH_M32: case XI_ARITH_M64: case XI_ARITH_I32:
            case XI_ARITH_REG: case XI_ARITH_STI: {
                //   M32/REG: st0 <- arith(rf, a=st0, b=operand)
                //   STI:     st(i) <- arith(rev[rf], a=st(i), b=st0), DE-group pops
                static const u8 rev[8] = {X87::OP_add, X87::OP_mul, X87::OP_cmp, X87::OP_cmpp,
                                          X87::OP_subr, X87::OP_sub, X87::OP_divr, X87::OP_div};
                const bool is_sti = kind == XI_ARITH_STI;
                const u32 aop = is_sti ? rev[rf] : rf;
                const u32 kt = is_sti ? ki : k0;
                MIR_reg_t fa{}, fb{};
                if (kind == XI_ARITH_M32 || kind == XI_ARITH_I32) {
                    const u32 seg = ea_seg(c);
                    e.stage_cyc_extra = 10;
                    emit_ea(e, c);
                    fault_note_begin();
                    mem_read(e, seg, e.tea, 4, e.t2, SK_CACHED);
                    fault_note_end();
                    e.stage_cyc_extra = 0;
                    if (kind == XI_ARITH_I32) {
                        e.e2(MIR_EXT32, e.r(e.t2), e.r(e.t2));
                        e.e2(e.x87_double ? MIR_I2D : MIR_I2F,
                             e.r(e.fvu), e.r(e.t2));
                    } else {
                        e.e2(MIR_MOV, e.r(e.oa), e.r(e.t2));
                        if (e.x87_double) {
                            e.e2(MIR_I2FB, e.r(e.f32tmp), e.r(e.t2));
                            e.e2(MIR_F2D, e.r(e.fvu), e.r(e.f32tmp));
                        } else {
                            e.e2(MIR_I2FB, e.r(e.fvu), e.r(e.t2));
                        }
                    }
                    fa = e.xs[k0].v;
                    fb = e.fvu;
                } else if (kind == XI_ARITH_M64) {
                    const u32 seg = ea_seg(c);
                    e.stage_cyc_extra = 10;
                    emit_ea(e, c);
                    fault_note_begin();
                    mem_read(e, seg, e.tea, 8, e.t2, SK_CACHED);
                    e.e2(MIR_MOV, e.r(e.oa), e.r(e.t2));
                    fault_note_end();
                    e.stage_cyc_extra = 0;
                    e.e2(MIR_I2DB, e.r(e.f64tmp), e.r(e.t2));
                    if (e.x87_double) {
                        fa = e.xs[k0].v;
                        fb = e.f64tmp;
                    } else {
                        e.e2(MIR_D2F, e.r(e.fvu), e.r(e.f64tmp));
                        fa = e.xs[k0].v;
                        fb = e.fvu;
                    }
                } else {
                    if (is_sti) {
                        fa = e.xs[ki].v;
                        fb = e.xs[k0].v;
                    } else {
                        fa = e.xs[k0].v;
                        fb = e.xs[ki].v;
                    }
                }
                switch (aop) {
                    case X87::OP_add: e.e3(e.xadd(), e.r(e.fvt), e.r(fa), e.r(fb)); break;
                    case X87::OP_mul: e.e3(e.xmul(), e.r(e.fvt), e.r(fa), e.r(fb)); break;
                    case X87::OP_sub: e.e3(e.xsub(), e.r(e.fvt), e.r(fa), e.r(fb)); break;
                    case X87::OP_subr: e.e3(e.xsub(), e.r(e.fvt), e.r(fb), e.r(fa)); break;
                    case X87::OP_div: e.e3(e.xdiv(), e.r(e.fvt), e.r(fa), e.r(fb)); break;
                    default: e.e3(e.xdiv(), e.r(e.fvt), e.r(fb), e.r(fa)); break;
                }
                const MIR_reg_t wide_b = kind == XI_ARITH_M64 && !e.x87_double ? e.f64tmp : fb;
                const MIR_reg_t divisor = aop == X87::OP_div ? wide_b :
                    aop == X87::OP_divr ? fa : MIR_NON_VAR;
                commit_result(kt, [&] { emit_x87_special_status(e, nb, e.x87_double, e.t3, fa, fb, divisor); });
                const bool mem_arith = kind == XI_ARITH_M32 || kind == XI_ARITH_M64 ||
                                       kind == XI_ARITH_I32;
                note(mem_arith);
                if (kind == XI_ARITH_M32) {
                    MIR_label_t Lnd = e.lab();
                    e.e3(MIR_AND, e.r(e.t3), e.r(e.oa), e.i(0x7FFFFFFF));
                    e.br(MIR_BEQ, Lnd, e.r(e.t3), e.i(0));
                    e.e3(MIR_AND, e.r(e.t0), e.r(e.t3), e.i(0x7F800000));
                    e.br(MIR_BNE, Lnd, e.r(e.t0), e.i(0));
                    e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U16, e.L->fsw, e.cpu));
                    e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.i(0x0002));
                    e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fsw, e.cpu), e.r(e.t5));
                    e.place(Lnd);
                } else if (kind == XI_ARITH_M64) {
                    MIR_label_t Lnd = e.lab();
                    e.e3(MIR_AND, e.r(e.t3), e.r(e.oa),
                         e.i(0x7FFFFFFFFFFFFFFFll));
                    e.br(MIR_BEQ, Lnd, e.r(e.t3), e.i(0));
                    e.e3(MIR_AND, e.r(e.t0), e.r(e.t3),
                         e.i(0x7FF0000000000000ll));
                    e.br(MIR_BNE, Lnd, e.r(e.t0), e.i(0));
                    e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U16, e.L->fsw, e.cpu));
                    e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.i(X87::SW_DE));
                    e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fsw, e.cpu), e.r(e.t5));
                    e.place(Lnd);
                }
                c1_clear();
                if (is_sti && c.opcode == 0xDE) { // the P forms pop
                    tag_store(k0, X87::TAG_empty);
                    e.xs[k0].res = ectx::XS_GHOST;
                    e.xu--;
                }
                return true;
            }
            default:
                return false;
        }
    }

    // m32 store status: OE|PE, UE|PE or PE when inexact, nothing for infinity or a NaN.
    static void emit_x87_store32_conversion(ectx &e) {
        e.ensure_x87_host_control();
        e.e2(MIR_D2F, e.r(e.f32tmp), e.r(e.f64tmp));
        e.e2(MIR_F2IB, e.r(e.ores), e.r(e.f32tmp));
        e.e2(MIR_F2D, e.r(e.f64cmp), e.r(e.f32tmp));

        e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U16, e.L->fsw, e.cpu));
        e.e3(MIR_AND, e.r(e.t5), e.r(e.t5),
             e.i(~static_cast<i64>(X87::SW_C1)));
        e.e3(MIR_DNE, e.r(e.t4), e.r(e.f64cmp), e.r(e.f64tmp));
        MIR_label_t Lexact = e.lab(), Lunderflow = e.lab(), Lstatus_done = e.lab();
        e.br(MIR_BEQ, Lexact, e.r(e.t4), e.i(0));
        e.e3(MIR_DEQ, e.r(e.t4), e.r(e.f64tmp), e.r(e.f64tmp)); // 0: a NaN
        e.br(MIR_BEQ, Lexact, e.r(e.t4), e.i(0));
        e.e3(MIR_AND, e.r(e.t4), e.r(e.ores), e.i(0x7FFFFFFF));
        e.e3(MIR_AND, e.r(e.t4), e.r(e.t4), e.i(0x7F800000));
        e.br(MIR_BEQ, Lunderflow, e.r(e.t4), e.i(0));
        MIR_label_t Linexact = e.lab();
        e.br(MIR_BNE, Linexact, e.r(e.t4), e.i(0x7F800000));
        e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.i(X87::SW_OE | X87::SW_PE));
        e.jmp(Lstatus_done);
        e.place(Lunderflow);
        e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.i(X87::SW_UE | X87::SW_PE));
        e.jmp(Lstatus_done);
        e.place(Linexact);
        e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.i(X87::SW_PE));
        e.jmp(Lstatus_done);
        e.place(Lexact);
        e.place(Lstatus_done);
        e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fsw, e.cpu), e.r(e.t5));
    }

    static void emit_x87_host_control_in_arm(ectx &e, MIR_reg_t scratch) {
        if (e.x87_host_control_clean) return;
        MIR_label_t Lclean = e.lab();
        e.e2(MIR_MOV, e.r(scratch), e.m(MIR_T_U8, e.L->fhost_control_pending, e.cpu));
        e.br(MIR_BEQ, Lclean, e.r(scratch), e.i(0));
        e.call_direct_rv0(reinterpret_cast<const void *>(&h_x87_apply_host_control), scratch);
        e.place(Lclean);
        e.sse_forget();
    }

    // A popped register keeps its value: FSAVE/FXSAVE store it and MMX reads it.
    static void emit_x87_retire_width(ectx &e, MIR_reg_t p, MIR_reg_t mask, MIR_reg_t scratch) {
        MIR_label_t Lnarrow = e.lab();
        e.e3(MIR_URSH, e.r(scratch), e.r(mask), e.r(p));
        e.e3(MIR_AND, e.r(scratch), e.r(scratch), e.i(1));
        e.br(MIR_BEQ, Lnarrow, e.r(scratch), e.i(0));
        emit_x87_host_control_in_arm(e, scratch);
        e.e3(MIR_LSH, e.r(scratch), e.r(p), e.i(3));
        e.e2(MIR_DMOV, e.r(e.f64tmp), e.mi(MIR_T_D, e.L->fst_d, e.cpu, scratch));
        e.e2(MIR_D2F, e.r(e.f32tmp), e.r(e.f64tmp));
        e.e3(MIR_LSH, e.r(scratch), e.r(p), e.i(2));
        e.e2(MIR_FMOV, e.mi(MIR_T_F, e.L->fst_f, e.cpu, scratch), e.r(e.f32tmp));
        e.place(Lnarrow);
    }

    static bool emit_x87_known_wide_resident(ectx &e, native_block *nb, u8 live_mask,
                                           bool dynamic_st0 = false, u8 dynamic_regs = 0) {
        if (e.st->x87precision != X87::core::NATIVE_FP32 || e.x87_double) return false;
        const cell_t &c = e.cell();
        const u32 kind = x87_inline_kind(c);
        const u8 rf = static_cast<u8>((c.modrm >> 3) & 7);
        const u32 sti = c.modrm & 7;
        const bool fild64 = kind == XI_FILD64;
        const bool fld64 = e.region_x87 && kind == XI_FLD64;
        const bool fild32 = e.region_x87 && kind == XI_FILD32;
        const bool reg_arith = kind == XI_ARITH_REG || kind == XI_ARITH_STI;
        const bool mem_arith = kind == XI_ARITH_M32 || kind == XI_ARITH_M64 ||
                               kind == XI_ARITH_I32;
        const bool mem64 = kind == XI_ARITH_M64;
        const bool integer_source = kind == XI_ARITH_I32;
        assert(!dynamic_st0 || (e.region_x87_dual && mem64));
        const bool store32 = kind == XI_FST32 || kind == XI_FSTP32;
        const bool store64 = kind == XI_FST64 || kind == XI_FSTP64;
        const bool fsqrt = kind == XI_FSQRT;
        const bool compare = kind == XI_CMP_M32 || kind == XI_CMP_M64 ||
                             kind == XI_CMP_REG || kind == XI_FCOMPP;
        if (kind == XI_FLD32) return emit_x87_inline(e, nb, kind);
        if (!fild64 && !fld64 && !fild32 && !reg_arith && !mem_arith &&
            !store32 && !store64 && !fsqrt && !compare) return false;
        if (mem_arith && !mem64 && !(live_mask & 1))
            return emit_x87_inline(e, nb, kind);
        e.x87_meta_acquire();

        const u32 k0 = e.kof(0);
        const u32 ki = e.kof(static_cast<i32>(sti));
        const auto tag_addr = [&](u32 k, MIR_reg_t scratch) { e.xslot_reg(k, scratch); };
        const auto tag_store = [&](u32 k, i64 value) {
            e.x87_tag_write(k, e.i(value), true);
        };
        const auto require_slot = [&](u32 k) {
            tag_addr(k, e.t3);
            e.x87_tag_read(k, e.t0);
            MIR_label_t Lnonempty = e.lab();
            e.br(MIR_BNE, Lnonempty, e.r(e.t0), e.i(X87::TAG_empty));
            emit_x87_ci_bail(e, nb);
            e.place(Lnonempty);
            e.e3(MIR_AND, e.r(e.t0), e.r(e.xraw), e.i(1u << k));
            MIR_label_t Lnot_raw = e.lab();
            e.br(MIR_BEQ, Lnot_raw, e.r(e.t0), e.i(0));
            emit_x87_ci_bail(e, nb);
            e.place(Lnot_raw);
        };
        const auto require_empty = [&](u32 k) {
            tag_addr(k, e.t3);
            e.x87_tag_read(k, e.t0);
            MIR_label_t Lempty = e.lab();
            e.br(MIR_BEQ, Lempty, e.r(e.t0), e.i(X87::TAG_empty));
            emit_x87_ci_bail(e, nb);
            e.place(Lempty);
        };
        const auto require_finite = [&](u32 k) {
            tag_addr(k, e.t3);
            e.x87_tag_read(k, e.t0);
            MIR_label_t Lnonempty = e.lab(), Lfinite = e.lab();
            e.br(MIR_BNE, Lnonempty, e.r(e.t0), e.i(X87::TAG_empty));
            emit_x87_ci_bail(e, nb);
            e.place(Lnonempty);
            e.br(MIR_BNE, Lfinite, e.r(e.t0), e.i(X87::TAG_special));
            emit_x87_ci_bail(e, nb);
            e.place(Lfinite);
            e.e3(MIR_AND, e.r(e.t0), e.r(e.xraw), e.i(1u << k));
            MIR_label_t Lnot_raw = e.lab();
            e.br(MIR_BEQ, Lnot_raw, e.r(e.t0), e.i(0));
            emit_x87_ci_bail(e, nb);
            e.place(Lnot_raw);
        };
        const auto ensure_narrow = [&](u32 k, bool checked = false) {
            if (e.xs[k].res == ectx::XS_RES) return true;
            const bool refill = e.xs[k].res == ectx::XS_UNKNOWN;
            if (!refill && e.xs[k].res != ectx::XS_PIN) return false;
            if (!checked) require_slot(k);
            if (refill) {
                if (e.region_x87) {
                    e.e2(MIR_FMOV, e.r(e.xs[k].v), e.r(e.region_x87_payload[k]));
                } else {
                    tag_addr(k, e.t3);
                    e.e3(MIR_LSH, e.r(e.t3), e.r(e.t3), e.i(2));
                    e.e2(MIR_FMOV, e.r(e.xs[k].v),
                         e.mi(MIR_T_F, e.L->fst_f, e.cpu, e.t3));
                }
            }
            e.xs[k].res = ectx::XS_RES;
            e.x87_res_count++;
            return true;
        };
        const auto load_wide = [&](u32 k, MIR_reg_t dst, bool checked = false) {
            if (!checked) require_slot(k);
            if (e.region_x87) {
                const u32 logical = (k + e.xu) & 7;
                if (e.region_x87_known & (1u << logical)) {
                    e.e2(e.region_x87_known_wide & (1u << logical) ? MIR_DMOV : MIR_F2D,
                         e.r(dst), e.r(e.region_x87_known_wide & (1u << logical)
                             ? e.region_x87_side[k] : e.region_x87_payload[k]));
                } else if (dynamic_regs & (1u << logical)) {
                    MIR_label_t wide = e.lab(), ready = e.lab();
                    e.e3(MIR_AND, e.r(e.t0), e.r(e.region_x87_wide), e.i(1u << k));
                    e.br(MIR_BNE, wide, e.r(e.t0), e.i(0));
                    e.e2(MIR_F2D, e.r(dst), e.r(e.region_x87_payload[k]));
                    e.jmp(ready);
                    e.place(wide);
                    e.e2(MIR_DMOV, e.r(dst), e.r(e.region_x87_side[k]));
                    e.place(ready);
                } else e.e2(MIR_DMOV, e.r(dst), e.r(e.region_x87_side[k]));
                return;
            }
            tag_addr(k, e.t3);
            e.e3(MIR_LSH, e.r(e.t3), e.r(e.t3), e.i(3));
            e.e2(MIR_DMOV, e.r(dst), e.mi(MIR_T_D, e.L->fst_d, e.cpu, e.t3));
        };
        const auto set_wide_bit = [&](u32 k, bool set) {
            if (e.region_x87) {
                e.e3(set ? MIR_OR : MIR_AND, e.r(e.region_x87_wide), e.r(e.region_x87_wide),
                     e.i(set ? 1u << k : 255 ^ (1u << k)));
                return;
            }
            tag_addr(k, e.t3);
            e.e2(MIR_MOV, e.r(e.t2), e.i(1));
            e.e3(MIR_LSH, e.r(e.t2), e.r(e.t2), e.r(e.t3));
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
            if (set) {
                e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.r(e.t2));
            } else {
                e.e3(MIR_XOR, e.r(e.t2), e.r(e.t2), e.i(-1));
                e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t2));
            }
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fwide, e.cpu), e.r(e.t0));
        };
        const auto sync_narrow_guard = [&](u8 next_mask) {
            if (e.region_x87) return;
            e.e2(MIR_MOV, e.r(e.t4), e.m(MIR_T_I64, e.L->nsm, e.cpu));
            if (next_mask) {
                e.e3(MIR_AND, e.r(e.t4), e.r(e.t4),
                     e.i(~static_cast<i64>(C::NSM_X87_WIDE)));
                e.e3(MIR_OR, e.r(e.t4), e.r(e.t4), e.i(C::NSM_X87_NARROW));
            } else {
                e.e3(MIR_AND, e.r(e.t4), e.r(e.t4),
                     e.i(~static_cast<i64>(C::NSM_X87_NARROW)));
                e.e3(MIR_OR, e.r(e.t4), e.r(e.t4), e.i(C::NSM_X87_WIDE));
            }
            e.e2(MIR_MOV, e.m(MIR_T_I64, e.L->nsm, e.cpu), e.r(e.t4));
            e.e2(MIR_MOV, e.r(e.gmask), e.r(e.t4));
        };
        const auto forget_narrow_value = [&](u32 k, bool preserve_payload = false) {
            if (preserve_payload && e.xs[k].dirty &&
                (e.xs[k].res == ectx::XS_RES || e.xs[k].res == ectx::XS_GHOST)) {
                if (e.region_x87) {
                    e.e2(MIR_FMOV, e.r(e.region_x87_payload[k]), e.r(e.xs[k].v));
                } else {
                    tag_addr(k, e.t3);
                    e.e3(MIR_LSH, e.r(e.t3), e.r(e.t3), e.i(2));
                    e.e2(MIR_FMOV, e.mi(MIR_T_F, e.L->fst_f, e.cpu, e.t3), e.r(e.xs[k].v));
                }
            }
            if (e.xs[k].res == ectx::XS_RES || e.xs[k].res == ectx::XS_GHOST)
                e.x87_res_count--;
            e.xs[k].res = ectx::XS_UNKNOWN;
            e.xs[k].dirty = false;
        };
        const auto retire_wide = [&](u32 k, MIR_reg_t narrowed = MIR_NON_VAR) {
            forget_narrow_value(k);
            if (narrowed != MIR_NON_VAR) {
                e.e2(MIR_FMOV, e.r(e.xs[k].v), e.r(narrowed));
            } else {
                load_wide(k, e.f64tmp, true);
                e.ensure_x87_host_control();
                e.e2(MIR_D2F, e.r(e.xs[k].v), e.r(e.f64tmp));
            }
            e.xs[k].res = ectx::XS_GHOST;
            e.xs[k].dirty = true;
            e.x87_res_count++;
        };
        const auto note = [&](bool memory) {
            e.x87_last_opc = static_cast<u16>(e.X87_NOTE_PRESENT | ((c.opcode & 7u) << 8) | c.modrm);
            e.x87_last_eip = e.offs[e.k];
            e.x87_last_seg = memory ? static_cast<i32>(ea_seg(c)) : -1;
            if (memory) {
                e.x87_data_valid = true;
                e.x87_data_seg = static_cast<i32>(ea_seg(c));
                e.e2(MIR_MOV, e.r(e.xlea), e.r(e.tea));
            }
        };
        const auto c1_clear = [&] { e.x87_defer_c1_clear(); };

        if (compare) {
            const bool mem32 = kind == XI_CMP_M32;
            const bool mem64 = kind == XI_CMP_M64;
            const bool fcompp = kind == XI_FCOMPP;
            const u32 logical_b = fcompp ? 1 : sti;
            const u32 kb = e.kof(static_cast<i32>(logical_b));
            const bool wide0 = (live_mask & 1) != 0;
            const bool wideb = !mem32 && !mem64 &&
                               (live_mask & (1u << logical_b)) != 0;

            if (!wide0 && !wideb)
                return emit_x87_inline(e, nb, kind);

            require_finite(k0);
            MIR_reg_t fa{};
            if (wide0) {
                load_wide(k0, e.f64tmp, true);
                fa = e.f64tmp;
            } else {
                if (!ensure_narrow(k0, true)) return false;
                e.e2(MIR_F2D, e.r(e.f64tmp), e.r(e.xs[k0].v));
                fa = e.f64tmp;
            }

            MIR_reg_t fb{};
            if (mem32 || mem64) {
                const u32 seg = ea_seg(c);
                e.stage_cyc_extra = 10;
                emit_ea(e, c);
                e.x87_fault_opc = static_cast<u16>(e.X87_NOTE_PRESENT | ((c.opcode & 7u) << 8) |
                                                   c.modrm);
                e.x87_fault_eip = e.offs[e.k];
                e.x87_fault_seg = static_cast<i32>(seg);
                e.x87_fault_ea = e.tea;
                if (mem32) {
                    mem_read(e, seg, e.tea, 4, e.t2, SK_CACHED);
                } else {
                    mem_read(e, seg, e.tea, 8, e.t2, SK_CACHED);
                }
                e.x87_fault_opc = 0;
                e.x87_fault_eip = 0;
                e.x87_fault_seg = -1;
                e.x87_fault_ea = {};
                e.stage_cyc_extra = 0;

                // A denormal is valid with masked exceptions, but must set the architecturally
                // visible denormal flag.
                const i64 exp_mask = mem32 ? 0x7F800000ll : 0x7FF0000000000000ll;
                const i64 abs_mask = mem32 ? 0x7FFFFFFFll : 0x7FFFFFFFFFFFFFFFll;
                MIR_label_t Lfinite = e.lab(), Lnot_denorm = e.lab();
                e.e3(MIR_AND, e.r(e.t3), e.r(e.t2), e.i(exp_mask));
                e.br(MIR_BNE, Lfinite, e.r(e.t3), e.i(exp_mask));
                emit_x87_ci_bail(e, nb);
                e.place(Lfinite);
                e.e3(MIR_AND, e.r(e.t3), e.r(e.t2), e.i(abs_mask));
                e.br(MIR_BEQ, Lnot_denorm, e.r(e.t3), e.i(0));
                e.e3(MIR_AND, e.r(e.t0), e.r(e.t3), e.i(exp_mask));
                e.br(MIR_BNE, Lnot_denorm, e.r(e.t0), e.i(0));
                e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U16, e.L->fsw, e.cpu));
                e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.i(X87::SW_DE));
                e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fsw, e.cpu), e.r(e.t5));
                e.place(Lnot_denorm);

                if (mem32) {
                    e.e2(MIR_I2FB, e.r(e.f32tmp), e.r(e.t2));
                    e.e2(MIR_F2D, e.r(e.f64cmp), e.r(e.f32tmp));
                } else {
                    e.e2(MIR_I2DB, e.r(e.f64cmp), e.r(e.t2));
                }
                fb = e.f64cmp;
                note(true);
            } else {
                require_finite(kb);
                if (wideb) {
                    load_wide(kb, e.f64cmp, true);
                } else {
                    if (!ensure_narrow(kb, true)) return false;
                    e.e2(MIR_F2D, e.r(e.f64cmp), e.r(e.xs[kb].v));
                }
                fb = e.f64cmp;
                note(false);
            }

            e.emit_x87_comparison(true, fa, fb);
            e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U16, e.L->fsw, e.cpu));
            e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.i(~0x4700ll));
            e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.r(e.t0));
            e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fsw, e.cpu), e.r(e.t5));

            const u32 pops = fcompp ? 2 : rf == X87::OP_cmpp ? 1 : 0;
            for (u32 n = 0; n < pops; n++) {
                const u32 kp = (k0 + n) & 7;
                tag_store(kp, X87::TAG_empty);
                if (live_mask & (1u << n)) retire_wide(kp);
                else e.xs[kp].res = ectx::XS_GHOST;
                set_wide_bit(kp, false);
            }
            e.xu -= static_cast<i32>(pops);
            u8 next_mask = live_mask;
            bool next_unknown = false;
            track_x87_wide_helper(c, next_mask, next_unknown, true);
            sync_narrow_guard(next_mask);
            return true;
        }

        if (fsqrt) {
            const bool wide0 = (live_mask & 1) != 0;
            if (!wide0)
                return emit_x87_inline(e, nb, kind);

            require_finite(k0);
            load_wide(k0, e.f64tmp, true);
            e.e2(MIR_MOV, e.r(e.t0), e.i(0));
            e.e2(MIR_I2D, e.r(e.f64cmp), e.r(e.t0));
            e.e3(MIR_DLT, e.r(e.t0), e.r(e.f64tmp), e.r(e.f64cmp));
            MIR_label_t Lnonnegative = e.lab();
            e.br(MIR_BEQ, Lnonnegative, e.r(e.t0), e.i(0));
            emit_x87_ci_bail(e, nb);
            e.place(Lnonnegative);

            e.ensure_x87_host_control();
            e.e2(MIR_D2F, e.r(e.f32tmp), e.r(e.f64tmp));
            e.e2(MIR_FSQRT, e.r(e.fvt), e.r(e.f32tmp));

            e.e2(MIR_F2IB, e.r(e.t2), e.r(e.fvt));
            e.e3(MIR_AND, e.r(e.t3), e.r(e.t2), e.i(0x7FFFFFFFll));
            MIR_label_t Lzero = e.lab(), Lspecial = e.lab(), Lcommit = e.lab();
            e.br(MIR_BEQ, Lzero, e.r(e.t3), e.i(0));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t3), e.i(0x7F800000ll));
            e.br(MIR_BEQ, Lspecial, e.r(e.t0), e.i(0));
            e.br(MIR_BEQ, Lspecial, e.r(e.t0), e.i(0x7F800000ll));
            tag_store(k0, X87::TAG_valid);
            e.jmp(Lcommit);
            e.place(Lspecial);
            emit_x87_ci_bail(e, nb);
            e.place(Lzero);
            tag_store(k0, X87::TAG_zero);
            e.place(Lcommit);

            forget_narrow_value(k0);
            e.e2(MIR_FMOV, e.r(e.xs[k0].v), e.r(e.fvt));
            e.xs[k0].res = ectx::XS_RES;
            e.xs[k0].dirty = true;
            e.x87_res_count++;
            set_wide_bit(k0, false);
            c1_clear();
            note(false);
            sync_narrow_guard(static_cast<u8>(live_mask & ~1u));
            return true;
        }

        if (fild64 || fld64 || fild32) {
            const u32 kt = e.kof(-1);
            if (e.xs[kt].res == ectx::XS_RES) return false;
            require_empty(kt);
            e.ensure_x87_host_control();
            const u32 seg = ea_seg(c);
            e.stage_cyc_extra = 10;
            emit_ea(e, c);
            e.x87_fault_opc = static_cast<u16>(e.X87_NOTE_PRESENT | ((c.opcode & 7u) << 8) | c.modrm);
            e.x87_fault_eip = e.offs[e.k];
            e.x87_fault_seg = static_cast<i32>(seg);
            e.x87_fault_ea = e.tea;
            mem_read(e, seg, e.tea, fild32 ? 4 : 8, e.t2, SK_CACHED);
            e.e2(fild32 ? MIR_EXT32 : MIR_MOV, e.r(e.oa), e.r(e.t2));
            e.x87_fault_opc = 0;
            e.x87_fault_eip = 0;
            e.x87_fault_seg = -1;
            e.x87_fault_ea = {};
            e.stage_cyc_extra = 0;
            if (fld64) {
                MIR_label_t finite = e.lab(), normal = e.lab();
                e.e3(MIR_AND, e.r(e.t2), e.r(e.oa), e.i(0x7fffffffffffffffll));
                e.br(MIR_BEQ, finite, e.r(e.t2), e.i(0));
                e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(0x7ff0000000000000ll));
                e.br(MIR_BNE, normal, e.r(e.t2), e.i(0));
                emit_x87_ci_bail(e, nb);
                e.place(normal);
                e.br(MIR_BNE, finite, e.r(e.t2), e.i(0x7ff0000000000000ll));
                emit_x87_ci_bail(e, nb);
                e.place(finite);
            }
            e.e2(fld64 ? MIR_I2DB : MIR_I2D, e.r(e.f64tmp), e.r(e.oa));
            if (e.region_x87) {
                e.e2(MIR_DMOV, e.r(e.region_x87_side[kt]), e.r(e.f64tmp));
            } else {
                tag_addr(kt, e.t3);
                e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(3));
                e.e2(MIR_DMOV, e.mi(MIR_T_D, e.L->fst_d, e.cpu, e.t4), e.r(e.f64tmp));
            }
            MIR_label_t Lnonzero = e.lab(), Ltag_done = e.lab();
            if (fld64) e.e3(MIR_AND, e.r(e.oa), e.r(e.oa), e.i(0x7fffffffffffffffll));
            e.br(MIR_BNE, Lnonzero, e.r(e.oa), e.i(0));
            tag_store(kt, X87::TAG_zero);
            e.jmp(Ltag_done);
            e.place(Lnonzero);
            tag_store(kt, X87::TAG_valid);
            e.place(Ltag_done);
            set_wide_bit(kt, true);
            forget_narrow_value(kt, true);
            e.xu++;
            sync_narrow_guard(static_cast<u8>((live_mask << 1) | 1));
            note(true);
            c1_clear(); // a load: C1 = 0
            return true;
        }

        const bool wide0 = (live_mask & 1) != 0;
        if (store32 && !wide0) return emit_x87_inline(e, nb, kind);
        if (store32) {
            require_slot(k0);
            const u32 seg = ea_seg(c);
            e.stage_cyc_extra = 10;
            emit_ea(e, c);
            e.x87_fault_opc = static_cast<u16>(e.X87_NOTE_PRESENT | ((c.opcode & 7u) << 8) | c.modrm);
            e.x87_fault_eip = e.offs[e.k];
            e.x87_fault_seg = static_cast<i32>(seg);
            e.x87_fault_ea = e.tea;
            mem_write_resolve(e, seg, e.tea, 4);
            e.x87_fault_opc = 0; e.x87_fault_eip = 0;
            e.x87_fault_seg = -1; e.x87_fault_ea = {};
            load_wide(k0, e.f64tmp, true);
            emit_x87_store32_conversion(e);
            note(true);
            mem_write_commit(e, 4, e.ores);
            if (kind == XI_FSTP32) {
                tag_store(k0, X87::TAG_empty);
                retire_wide(k0, e.f32tmp);
                set_wide_bit(k0, false);
                e.xu--;
            }
            e.stage_cyc_extra = 0;
            sync_narrow_guard(kind == XI_FSTP32 ? static_cast<u8>(live_mask >> 1) : live_mask);
            return true;
        }
        if (store64 && !wide0)
            return emit_x87_inline(e, nb, kind);
        if (store64) {
            require_slot(k0);
            const u32 seg = ea_seg(c);
            e.stage_cyc_extra = 10;
            emit_ea(e, c);
            e.x87_fault_opc = static_cast<u16>(e.X87_NOTE_PRESENT | ((c.opcode & 7u) << 8) | c.modrm);
            e.x87_fault_eip = e.offs[e.k];
            e.x87_fault_seg = static_cast<i32>(seg);
            e.x87_fault_ea = e.tea;
            mem_write_resolve(e, seg, e.tea, 8);
            e.x87_fault_opc = 0;
            e.x87_fault_eip = 0;
            e.x87_fault_seg = -1;
            e.x87_fault_ea = {};
            if (e.region_x87) {
                e.e2(MIR_D2IB, e.r(e.ores), e.r(e.region_x87_side[k0]));
            } else {
                tag_addr(k0, e.t3);
                e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(3));
                e.e2(MIR_MOV, e.r(e.ores), e.mi(MIR_T_U64, e.L->fst_d, e.cpu, e.t4));
            }
            c1_clear();
            note(true);
            mem_write_commit(e, 8, e.ores);
            if (kind == XI_FSTP64) {
                tag_store(k0, X87::TAG_empty);
                retire_wide(k0);
                set_wide_bit(k0, false);
                e.xu--;
            }
            e.stage_cyc_extra = 0;
            sync_narrow_guard(kind == XI_FSTP64
                                  ? static_cast<u8>(live_mask >> 1)
                                  : live_mask);
            return true;
        }

        const bool is_sti = kind == XI_ARITH_STI;
        const bool widei = !mem_arith && ((live_mask | dynamic_regs) & (1u << sti)) != 0;
        if (!mem_arith && !wide0 && !widei)
            return emit_x87_inline(e, nb, kind);

        if (!mem64) {
            const u32 ka = is_sti ? ki : k0;
            const u32 kb = is_sti ? k0 : ki;
            const bool wide_a = is_sti ? widei : wide0;
            const bool wide_b = !mem_arith && (is_sti ? wide0 : widei);
            if (mem_arith) require_slot(k0);
            if (!wide_a && !ensure_narrow(ka, mem_arith)) return false;
            if (!mem_arith && !wide_b && !ensure_narrow(kb)) return false;
            if (wide_a) load_wide(ka, e.f64tmp, mem_arith);
            if (mem_arith) {
                const u32 seg = ea_seg(c);
                e.stage_cyc_extra = 10;
                emit_ea(e, c);
                e.x87_fault_opc = static_cast<u16>(e.X87_NOTE_PRESENT | ((c.opcode & 7u) << 8) | c.modrm);
                e.x87_fault_eip = e.offs[e.k];
                e.x87_fault_seg = static_cast<i32>(seg);
                e.x87_fault_ea = e.tea;
                mem_read(e, seg, e.tea, 4, e.t2, SK_CACHED);
                e.e2(MIR_MOV, e.r(e.oa), e.r(e.t2));
                e.x87_fault_opc = 0; e.x87_fault_eip = 0;
                e.x87_fault_seg = -1; e.x87_fault_ea = {};
                e.stage_cyc_extra = 0;
                if (!integer_source) {
                    MIR_label_t finite = e.lab();
                    e.e3(MIR_AND, e.r(e.t0), e.r(e.oa), e.i(0x7F800000ll));
                    e.br(MIR_BNE, finite, e.r(e.t0), e.i(0x7F800000ll));
                    emit_x87_ci_bail(e, nb);
                    e.place(finite);
                }
            } else if (wide_b) load_wide(kb, e.f64cmp);
            e.ensure_x87_host_control();
            MIR_reg_t fa = e.xs[ka].v, sa = e.xs[ka].v;
            if (wide_a) {
                e.e2(MIR_D2F, e.r(e.fvu), e.r(e.f64tmp));
                fa = e.fvu; sa = e.f64tmp;
            }
            MIR_reg_t fb = MIR_NON_VAR, sb = MIR_NON_VAR;
            if (mem_arith) {
                if (integer_source) {
                    e.e2(MIR_EXT32, e.r(e.t2), e.r(e.oa));
                    e.e2(MIR_I2F, e.r(e.f32tmp), e.r(e.t2));
                } else {
                    e.e2(MIR_I2FB, e.r(e.f32tmp), e.r(e.oa));
                }
                fb = sb = e.f32tmp;
            } else if (wide_b) {
                e.e2(MIR_D2F, e.r(e.f32tmp), e.r(e.f64cmp));
                fb = e.f32tmp; sb = e.f64cmp;
            } else {
                fb = sb = e.xs[kb].v;
            }
            static const u8 rev[8] = {X87::OP_add, X87::OP_mul, X87::OP_cmp, X87::OP_cmpp,
                                      X87::OP_subr, X87::OP_sub, X87::OP_divr, X87::OP_div};
            const u32 aop = is_sti ? rev[rf] : rf;
            switch (aop) {
                case X87::OP_add: e.e3(MIR_FADD, e.r(e.fvt), e.r(fa), e.r(fb)); break;
                case X87::OP_mul: e.e3(MIR_FMUL, e.r(e.fvt), e.r(fa), e.r(fb)); break;
                case X87::OP_sub: e.e3(MIR_FSUB, e.r(e.fvt), e.r(fa), e.r(fb)); break;
                case X87::OP_subr: e.e3(MIR_FSUB, e.r(e.fvt), e.r(fb), e.r(fa)); break;
                case X87::OP_div: e.e3(MIR_FDIV, e.r(e.fvt), e.r(fa), e.r(fb)); break;
                default: e.e3(MIR_FDIV, e.r(e.fvt), e.r(fb), e.r(fa)); break;
            }
            e.e2(MIR_F2IB, e.r(e.t2), e.r(e.fvt));
            e.e3(MIR_AND, e.r(e.t3), e.r(e.t2), e.i(0x7FFFFFFFll));
            MIR_label_t Lzero = e.lab(), Lspecial = e.lab(), Lcommit = e.lab();
            e.br(MIR_BEQ, Lzero, e.r(e.t3), e.i(0));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t3), e.i(0x7F800000ll));
            e.br(MIR_BEQ, Lspecial, e.r(e.t0), e.i(0));
            e.br(MIR_BEQ, Lspecial, e.r(e.t0), e.i(0x7F800000ll));
            tag_store(ka, X87::TAG_valid);
            e.jmp(Lcommit);
            e.place(Lspecial);
            {
                emit_x87_special_status(e, nb, false, e.t3, sa, sb,
                                        aop == X87::OP_div ? sb :
                                        aop == X87::OP_divr ? sa : MIR_NON_VAR);
                MIR_label_t Linf_nan = e.lab();
                e.e3(MIR_AND, e.r(e.t0), e.r(e.t3), e.i(0x7F800000ll));
                e.br(MIR_BNE, Linf_nan, e.r(e.t0), e.i(0));
                tag_store(ka, X87::TAG_valid);
                e.jmp(Lcommit);
                e.place(Linf_nan);
                tag_store(ka, X87::TAG_special);
                e.jmp(Lcommit);
            }
            e.place(Lzero);
            tag_store(ka, X87::TAG_zero);
            e.place(Lcommit);
            if (wide_a) {
                if (e.xs[ka].res != ectx::XS_RES && e.xs[ka].res != ectx::XS_GHOST)
                    e.x87_res_count++;
                e.xs[ka].res = ectx::XS_RES;
            }
            e.e2(MIR_FMOV, e.r(e.xs[ka].v), e.r(e.fvt));
            e.xs[ka].dirty = true;
            if (wide_a) set_wide_bit(ka, false);
            if (mem_arith && !integer_source) {
                MIR_label_t not_denormal = e.lab();
                e.e3(MIR_AND, e.r(e.t3), e.r(e.oa), e.i(0x7FFFFFFFll));
                e.br(MIR_BEQ, not_denormal, e.r(e.t3), e.i(0));
                e.e3(MIR_AND, e.r(e.t0), e.r(e.t3), e.i(0x7F800000ll));
                e.br(MIR_BNE, not_denormal, e.r(e.t0), e.i(0));
                e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U16, e.L->fsw, e.cpu));
                e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.i(X87::SW_DE));
                e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fsw, e.cpu), e.r(e.t5));
                e.place(not_denormal);
            }
            c1_clear();
            note(mem_arith);
            u8 next_mask = live_mask;
            bool next_unknown = false;
            track_x87_wide_helper(c, next_mask, next_unknown, true);
            if (is_sti && c.opcode == 0xDE) {
                tag_store(k0, X87::TAG_empty);
                if (k0 == ka) e.xs[k0].res = ectx::XS_GHOST;
                else if (!wide0 && e.xs[k0].res == ectx::XS_RES) e.xs[k0].res = ectx::XS_GHOST;
                else if (wide0) retire_wide(k0);
                set_wide_bit(k0, false);
                e.xu--;
            }
            sync_narrow_guard(next_mask);
            return true;
        }

        const u32 ka = is_sti ? ki : k0;
        const u32 kb = is_sti ? k0 : ki;
        const bool wide_a = is_sti ? widei : wide0;
        const bool wide_b = is_sti ? wide0 : widei;
        if (mem_arith) require_slot(k0);
        if (dynamic_st0) {
            MIR_label_t wide = e.lab(), ready = e.lab();
            e.e3(MIR_AND, e.r(e.t0), e.r(e.region_x87_wide), e.i(1u << k0));
            e.br(MIR_BNE, wide, e.r(e.t0), e.i(0));
            e.e2(MIR_F2D, e.r(e.f64tmp), e.r(e.region_x87_payload[k0]));
            e.jmp(ready);
            e.place(wide);
            e.e2(MIR_DMOV, e.r(e.f64tmp), e.r(e.region_x87_side[k0]));
            e.place(ready);
        } else if (wide_a) load_wide(ka, e.f64tmp, mem_arith);
        else {
            if (!ensure_narrow(ka, mem_arith)) return false;
            e.e2(MIR_F2D, e.r(e.f64tmp), e.r(e.xs[ka].v));
        }
        if (mem_arith) {
            const u32 seg = ea_seg(c);
            e.stage_cyc_extra = 10;
            emit_ea(e, c);
            e.x87_fault_opc = static_cast<u16>(e.X87_NOTE_PRESENT | ((c.opcode & 7u) << 8) | c.modrm);
            e.x87_fault_eip = e.offs[e.k];
            e.x87_fault_seg = static_cast<i32>(seg);
            e.x87_fault_ea = e.tea;
            mem_read(e, seg, e.tea, mem64 ? 8 : 4, e.t2, SK_CACHED);
            e.e2(MIR_MOV, e.r(e.oa), e.r(e.t2));
            e.x87_fault_opc = 0; e.x87_fault_eip = 0;
            e.x87_fault_seg = -1; e.x87_fault_ea = {};
            e.stage_cyc_extra = 0;
            if (!integer_source) {
                const i64 exponent = mem64 ? 0x7FF0000000000000ll : 0x7F800000ll;
                MIR_label_t finite = e.lab();
                e.e3(MIR_AND, e.r(e.t0), e.r(e.oa), e.i(exponent));
                e.br(MIR_BNE, finite, e.r(e.t0), e.i(exponent));
                emit_x87_ci_bail(e, nb);
                e.place(finite);
            }
            if (mem64) e.e2(MIR_I2DB, e.r(e.f64cmp), e.r(e.oa));
            else if (integer_source) {
                e.e2(MIR_EXT32, e.r(e.t2), e.r(e.oa));
                e.e2(MIR_I2D, e.r(e.f64cmp), e.r(e.t2));
            } else {
                e.e2(MIR_I2FB, e.r(e.f32tmp), e.r(e.oa));
                e.e2(MIR_F2D, e.r(e.f64cmp), e.r(e.f32tmp));
            }
        } else if (wide_b) load_wide(kb, e.f64cmp);
        else {
            if (!ensure_narrow(kb)) return false;
            e.e2(MIR_F2D, e.r(e.f64cmp), e.r(e.xs[kb].v));
        }
        e.ensure_x87_host_control();
        static const u8 rev[8] = {X87::OP_add, X87::OP_mul, X87::OP_cmp, X87::OP_cmpp,
                                  X87::OP_subr, X87::OP_sub, X87::OP_divr, X87::OP_div};
        const u32 aop = is_sti ? rev[rf] : rf;
        switch (aop) {
            case X87::OP_add:
                e.e3(MIR_DADD, e.r(e.f64res), e.r(e.f64tmp), e.r(e.f64cmp)); break;
            case X87::OP_mul:
                e.e3(MIR_DMUL, e.r(e.f64res), e.r(e.f64tmp), e.r(e.f64cmp)); break;
            case X87::OP_sub:
                e.e3(MIR_DSUB, e.r(e.f64res), e.r(e.f64tmp), e.r(e.f64cmp)); break;
            case X87::OP_subr:
                e.e3(MIR_DSUB, e.r(e.f64res), e.r(e.f64cmp), e.r(e.f64tmp)); break;
            case X87::OP_div:
                e.e3(MIR_DDIV, e.r(e.f64res), e.r(e.f64tmp), e.r(e.f64cmp)); break;
            default:
                e.e3(MIR_DDIV, e.r(e.f64res), e.r(e.f64cmp), e.r(e.f64tmp)); break;
        }

        e.e2(MIR_D2IB, e.r(e.t2), e.r(e.f64res));
        e.e3(MIR_AND, e.r(e.t3), e.r(e.t2), e.i(0x7FFFFFFFFFFFFFFFll));
        MIR_label_t Lzero = e.lab(), Lspecial = e.lab(), Lcommit = e.lab();
        e.br(MIR_BEQ, Lzero, e.r(e.t3), e.i(0));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.t3), e.i(0x7FF0000000000000ll));
        e.br(MIR_BEQ, Lspecial, e.r(e.t0), e.i(0));
        e.br(MIR_BEQ, Lspecial, e.r(e.t0), e.i(0x7FF0000000000000ll));
        tag_store(ka, X87::TAG_valid);
        e.jmp(Lcommit);
        e.place(Lspecial);
        emit_x87_special_status(e, nb, true, e.t3, e.f64tmp, e.f64cmp,
                                aop == X87::OP_div ? e.f64cmp :
                                aop == X87::OP_divr ? e.f64tmp : MIR_NON_VAR);
        tag_store(ka, X87::TAG_special);
        e.jmp(Lcommit);
        e.place(Lzero);
        tag_store(ka, X87::TAG_zero);
        e.place(Lcommit);
        if (e.region_x87) {
            e.e2(MIR_DMOV, e.r(e.region_x87_side[ka]), e.r(e.f64res));
        } else {
            tag_addr(ka, e.t3);
            e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(3));
            e.e2(MIR_DMOV, e.mi(MIR_T_D, e.L->fst_d, e.cpu, e.t4), e.r(e.f64res));
        }
        set_wide_bit(ka, true);
        forget_narrow_value(ka, true);
        if (mem_arith && !integer_source) {
            MIR_label_t not_denormal = e.lab();
            const i64 absolute = mem64 ? 0x7FFFFFFFFFFFFFFFll : 0x7FFFFFFFll;
            const i64 exponent = mem64 ? 0x7FF0000000000000ll : 0x7F800000ll;
            e.e3(MIR_AND, e.r(e.t3), e.r(e.oa), e.i(absolute));
            e.br(MIR_BEQ, not_denormal, e.r(e.t3), e.i(0));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t3), e.i(exponent));
            e.br(MIR_BNE, not_denormal, e.r(e.t0), e.i(0));
            e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U16, e.L->fsw, e.cpu));
            e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.i(X87::SW_DE));
            e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fsw, e.cpu), e.r(e.t5));
            e.place(not_denormal);
        }
        c1_clear();
        note(mem_arith);

        u8 next_mask = live_mask;
        bool next_unknown = false;
        track_x87_wide_helper(c, next_mask, next_unknown, true);
        if (is_sti && c.opcode == 0xDE) {
            tag_store(k0, X87::TAG_empty);
            if (k0 == ka || wide0) retire_wide(k0);
            else if (e.xs[k0].res == ectx::XS_RES) e.xs[k0].res = ectx::XS_GHOST;
            set_wide_bit(k0, false);
            e.xu--;
        }
        sync_narrow_guard(next_mask);
        return true;
    }

    static bool emit_region_x87_register(ectx &e, native_block *nb, u32 kind) {
        const bool push = kind == XI_FLD_ST;
        const bool store = kind == XI_FST_ST || kind == XI_FSTP_ST;
        const bool exchange = kind == XI_FXCH;
        const bool sign = kind == XI_FCHS || kind == XI_FABS;
        if (!push && !store && !exchange && !sign) return false;
        e.commit_deferred_nzcv(ectx::NZR_BRANCH);
        e.region_x87_merge();
        const i32 top = e.xu;
        e.region_x87_model();
        e.xu = top;
        const auto &c = e.cell();
        const u32 k0 = e.kof(0), ki = e.kof(c.modrm & 7), kt = e.kof(-1);
        const auto require_finite = [&](u32 k) {
            e.x87_tag_read(k, e.t0);
            MIR_label_t nonempty = e.lab(), finite = e.lab(), nonraw = e.lab();
            e.br(MIR_BNE, nonempty, e.r(e.t0), e.i(X87::TAG_empty));
            emit_x87_ci_bail(e, nb);
            e.place(nonempty);
            e.br(MIR_BNE, finite, e.r(e.t0), e.i(X87::TAG_special));
            emit_x87_region_snan_bail(e, nb, k);
            e.place(finite);
            e.e3(MIR_AND, e.r(e.t0), e.r(e.xraw), e.i(1u << k));
            e.br(MIR_BEQ, nonraw, e.r(e.t0), e.i(0));
            emit_x87_ci_bail(e, nb);
            e.place(nonraw);
        };
        if (push) {
            e.x87_tag_read(kt, e.t0);
            MIR_label_t empty = e.lab();
            e.br(MIR_BEQ, empty, e.r(e.t0), e.i(X87::TAG_empty));
            emit_x87_ci_bail(e, nb);
            e.place(empty);
            require_finite(ki);
        } else {
            require_finite(k0);
            if (exchange && ki != k0) require_finite(ki);
        }
        const auto copy_value = [&](u32 dst, u32 src, MIR_reg_t narrow, MIR_reg_t wide) {
            MIR_label_t wide_path = e.lab(), done = e.lab();
            e.e3(MIR_AND, e.r(e.t0), e.r(e.region_x87_wide), e.i(1u << src));
            e.br(MIR_BNE, wide_path, e.r(e.t0), e.i(0));
            e.e2(MIR_FMOV, e.r(e.region_x87_payload[dst]), e.r(narrow));
            e.jmp(done);
            e.place(wide_path);
            e.e2(MIR_DMOV, e.r(e.region_x87_side[dst]), e.r(wide));
            e.place(done);
        };
        if (push || store) {
            const u32 src = push ? ki : k0, dst = push ? kt : ki;
            if (src != dst) {
                copy_value(dst, src, e.region_x87_payload[src], e.region_x87_side[src]);
                e.e3(MIR_URSH, e.r(e.t0), e.r(e.region_x87_wide), e.i(src));
                e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1));
                e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(dst));
                e.e3(MIR_AND, e.r(e.region_x87_wide), e.r(e.region_x87_wide), e.i(255 ^ (1u << dst)));
                e.e3(MIR_OR, e.r(e.region_x87_wide), e.r(e.region_x87_wide), e.r(e.t0));
                e.x87_tag_read(src, e.t5);
                e.x87_tag_write(dst, e.r(e.t5), true);
            }
            if (push) ++e.xu;
            if (kind == XI_FSTP_ST) {
                e.x87_tag_write(k0, e.i(X87::TAG_empty), true);
                MIR_label_t narrow = e.lab();
                e.e3(MIR_AND, e.r(e.t0), e.r(e.region_x87_wide), e.i(1u << k0));
                e.br(MIR_BEQ, narrow, e.r(e.t0), e.i(0));
                emit_x87_host_control_in_arm(e, e.t0);
                e.e2(MIR_D2F, e.r(e.region_x87_payload[k0]), e.r(e.region_x87_side[k0]));
                e.place(narrow);
                e.e3(MIR_AND, e.r(e.region_x87_wide), e.r(e.region_x87_wide), e.i(255 ^ (1u << k0)));
                --e.xu;
            }
        } else if (exchange) {
            if (ki != k0) {
                e.e2(MIR_FMOV, e.r(e.region_x87_tmp), e.r(e.region_x87_payload[k0]));
                e.e2(MIR_DMOV, e.r(e.region_x87_side_tmp), e.r(e.region_x87_side[k0]));
                copy_value(k0, ki, e.region_x87_payload[ki], e.region_x87_side[ki]);
                copy_value(ki, k0, e.region_x87_tmp, e.region_x87_side_tmp);
                e.e3(MIR_URSH, e.r(e.t0), e.r(e.region_x87_wide), e.i(k0));
                e.e3(MIR_URSH, e.r(e.t2), e.r(e.region_x87_wide), e.i(ki));
                e.e3(MIR_XOR, e.r(e.t0), e.r(e.t0), e.r(e.t2));
                e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1));
                e.e3(MIR_LSH, e.r(e.t2), e.r(e.t0), e.i(k0));
                e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(ki));
                e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.r(e.t2));
                e.e3(MIR_XOR, e.r(e.region_x87_wide), e.r(e.region_x87_wide), e.r(e.t0));
                e.x87_tag_read(k0, e.t2);
                e.x87_tag_read(ki, e.t5);
                e.x87_tag_write(k0, e.r(e.t5));
                e.x87_tag_write(ki, e.r(e.t2));
                e.x87_swap_mmx_payload(k0, ki);
            }
        } else {
            MIR_label_t wide = e.lab(), done = e.lab();
            e.e3(MIR_AND, e.r(e.t0), e.r(e.region_x87_wide), e.i(1u << k0));
            e.br(MIR_BNE, wide, e.r(e.t0), e.i(0));
            e.e2(MIR_F2IB, e.r(e.t2), e.r(e.region_x87_payload[k0]));
            e.e3(kind == XI_FCHS ? MIR_XOR : MIR_AND, e.r(e.t2), e.r(e.t2),
                 e.i(kind == XI_FCHS ? 0x80000000ll : 0x7fffffffll));
            e.e2(MIR_I2FB, e.r(e.region_x87_payload[k0]), e.r(e.t2));
            e.jmp(done);
            e.place(wide);
            e.e2(MIR_D2IB, e.r(e.t2), e.r(e.region_x87_side[k0]));
            e.e3(kind == XI_FCHS ? MIR_XOR : MIR_AND, e.r(e.t2), e.r(e.t2),
                 e.i(kind == XI_FCHS ? static_cast<i64>(0x8000000000000000ull) : 0x7fffffffffffffffll));
            e.e2(MIR_I2DB, e.r(e.region_x87_side[k0]), e.r(e.t2));
            e.place(done);
        }
        // FLD ST(i), FST/FSTP ST(i), FXCH, FCHS and FABS all set C1 = 0.
        e.x87_defer_c1_clear();
        e.x87_last_opc = static_cast<u16>(e.X87_NOTE_PRESENT | ((c.opcode & 7u) << 8) | c.modrm);
        e.x87_last_eip = e.offs[e.k];
        e.x87_last_seg = -1;
        e.x87_compare_test_cell = UINT32_MAX;
        return true;
    }

    static bool emit_region_x87_dual(ectx &e, native_block *nb, u32 kind) {
        assert(e.region_x87_dual);
        if (emit_region_x87_register(e, nb, kind)) return true;
        const auto &c = e.cell();
        if (kind == XI_FLD32) return emit_x87_inline(e, nb, kind);
        const bool binary = kind == XI_ARITH_REG || kind == XI_ARITH_STI ||
            kind == XI_CMP_REG || kind == XI_FCOMPP;
        const bool exact_load = kind == XI_FILD64 || kind == XI_FILD32 || kind == XI_FLD64;
        const bool mem64 = kind == XI_ARITH_M64;
        const bool memory_arith = mem64 || kind == XI_ARITH_M32 || kind == XI_ARITH_I32;
        const bool known = binary || exact_load || memory_arith || kind == XI_FSQRT ||
            kind == XI_FST32 || kind == XI_FSTP32 ||
            kind == XI_FST64 || kind == XI_FSTP64 || kind == XI_CMP_M32 || kind == XI_CMP_M64;
        if (!known) {
            if (creates_x87_wide(c)) return false;
            MIR_label_t narrow = e.lab();
            e.br(MIR_BEQ, narrow, e.r(e.region_x87_wide), e.i(0));
            emit_x87_ci_bail(e, nb);
            e.place(narrow);
            return emit_x87_inline(e, nb, kind);
        }
        e.commit_deferred_nzcv(ectx::NZR_BRANCH);
        e.region_x87_merge();
        const i32 before_top = e.xu;
        e.region_x87_model();
        e.xu = before_top;
        const u32 other = kind == XI_FCOMPP ? 1 : c.modrm & 7;
        const bool reg_compare = kind == XI_CMP_REG || kind == XI_FCOMPP;
        const bool reg_arith = kind == XI_ARITH_REG || kind == XI_ARITH_STI;
        const u8 operands = static_cast<u8>(1u | (1u << other));
        u32 first_arm = 0, arms = exact_load || mem64 || reg_compare ? 1 : 2;
        if (arms == 2) {
            const u8 result_inputs = kind == XI_ARITH_STI ? operands : 1;
            const bool known_wide = (e.region_x87_known_wide & result_inputs) != 0;
            const bool known_narrow = (e.region_x87_known & result_inputs) == result_inputs && !known_wide;
            if (known_wide || known_narrow) { first_arm = known_wide; arms = 1; }
        }
        MIR_label_t done = e.lab();
        ectx bailout = e;
        bailout.cfg_trampolines.clear();
        assert(!e.region_x87_ci_exit);
        e.region_x87_ci_exit = e.lab();
        i32 after_top = before_top;
        u16 after_opc = e.x87_last_opc;
        u32 after_eip = e.x87_last_eip;
        i32 after_seg = e.x87_last_seg, after_data_seg = e.x87_data_seg;
        bool after_data_valid = e.x87_data_valid, after_c1 = e.x87_c1_pending;
        bool emitted = false;
        for (u32 arm_index = 0; arm_index < arms; ++arm_index) {
            const u32 a = first_arm + arm_index;
            MIR_label_t next = e.lab();
            const u8 unknown = operands & ~e.region_x87_known;
            const u8 mask = reg_compare ? u8((e.region_x87_known_wide | unknown) & operands) :
                reg_arith && kind == XI_ARITH_STI && a ? operands :
                u8(a | (kind == XI_ARITH_REG ? e.region_x87_known_wide & operands & ~1u : 0));
            const u8 dynamic = reg_compare ? unknown :
                reg_arith && kind == XI_ARITH_STI && a ? unknown :
                kind == XI_ARITH_REG && other                                               ? static_cast<u8>(unknown & ~1u) : 0;
            const u32 relevant = arms == 1 ? 0 : (1u << e.kof(0)) |
                (kind == XI_ARITH_STI ? 1u << e.kof(other) : 0);
            const u32 expected = 0;
            if (arm_index + 1 < arms) {
                e.e3(MIR_AND, e.r(e.t0), e.r(e.region_x87_wide), e.i(relevant));
                e.br(MIR_BNE, next, e.r(e.t0), e.i(expected));
            }
            ectx arm = e;
            arm.cfg_trampolines.clear();
            if (emit_x87_known_wide_resident(arm, nb, mask, mem64, dynamic)) {
                arm.region_x87_merge();
                assert(!emitted || after_top == arm.xu);
                after_top = arm.xu;
                after_opc = arm.x87_last_opc;
                after_eip = arm.x87_last_eip;
                after_seg = arm.x87_last_seg;
                after_data_seg = arm.x87_data_seg;
                after_data_valid = arm.x87_data_valid;
                after_c1 = (emitted && after_c1) || arm.x87_c1_pending;
                emitted = true;
                arm.jmp(done);
            } else {
                emit_x87_ci_bail(arm, nb);
            }
            arm.flush_cfg_trampolines();
            e.req |= arm.req;
            e.place(next);
        }
        bailout.place(e.region_x87_ci_exit);
        emit_indexed_ci_bail(bailout, nb, e.k);
        bailout.flush_cfg_trampolines();
        e.req |= bailout.req;
        e.region_x87_ci_exit = nullptr;
        e.place(done);
        e.xu = after_top;
        e.x87_c1_pending = after_c1;
        e.x87_last_opc = after_opc;
        e.x87_last_eip = after_eip;
        e.x87_last_seg = after_seg;
        e.x87_data_seg = after_data_seg;
        e.x87_data_valid = after_data_valid;
        e.x87_compare_test_cell = UINT32_MAX;
        return true;
    }

    static bool emit_x87_wide_native(ectx &e, native_block *nb, u8 live_mask,
                                     bool live_mask_unknown) {
        if (e.st->x87precision != X87::core::NATIVE_FP32 || e.x87_double) return false;
        const cell_t &c = e.cell();
        const u8 op = c.opcode;
        const u8 rf = static_cast<u8>((c.modrm >> 3) & 7);
        // The loads, register stores and sign ops below set C1 = 0; a push onto a full stack
        // sets it.
        const auto clear_c1 = [&] { e.x87_defer_c1_clear(); };
        const bool fnop = c.ea.is_reg && op == 0xD9 && c.modrm == 0xD0;
        if (fnop) {
            e.x87_last_opc = static_cast<u16>(e.X87_NOTE_PRESENT | ((op & 7u) << 8) | c.modrm);
            e.x87_last_eip = e.offs[e.k];
            e.x87_last_seg = -1;
            return true;
        }
        const bool load_const = c.ea.is_reg && op == 0xD9 &&
                                c.modrm >= 0xE8 && c.modrm <= 0xEE;
        if (load_const) {
            const u32 ci = c.modrm - 0xE8;
            static constexpr f64 host[7] = {
                1.0, 3.32192809488736234787, 1.44269504088896340736,
                3.14159265358979323846, 0.30102999566398119521,
                0.69314718055994530942, 0.0,
            };
            e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_U8, e.L->ftop, e.cpu));
            e.e3(MIR_ADD, e.r(e.t3), e.r(e.t3), e.i(7));
            e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(7));
            e.e2(MIR_MOV, e.r(e.t0), e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t3));
            MIR_label_t Lempty = e.lab();
            e.br(MIR_BEQ, Lempty, e.r(e.t0), e.i(X87::TAG_empty));
            emit_x87_ci_bail(e, nb);
            e.place(Lempty);

            e.ensure_x87_host_control();
            e.e2(MIR_MOV, e.r(e.t2),
                 e.i(static_cast<i64>(std::bit_cast<u64>(host[ci]))));
            e.e2(MIR_I2DB, e.r(e.f64tmp), e.r(e.t2));
            e.e2(MIR_D2F, e.r(e.f32tmp), e.r(e.f64tmp));
            e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(2));
            e.e2(MIR_FMOV, e.mi(MIR_T_F, e.L->fst_f, e.cpu, e.t4), e.r(e.f32tmp));
            e.e2(MIR_MOV, e.r(e.t5),
                 e.i(ci == 6 ? X87::TAG_zero : X87::TAG_valid));
            e.e2(MIR_MOV, e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t3), e.r(e.t5));

            e.e2(MIR_MOV, e.r(e.t4), e.i(1));
            e.e3(MIR_LSH, e.r(e.t4), e.r(e.t4), e.r(e.t3));
            e.e3(MIR_XOR, e.r(e.t5), e.r(e.t4), e.i(-1));
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t5));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu), e.r(e.t0));
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t5));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fwide, e.cpu), e.r(e.t0));
            MIR_label_t Lwide_remains = e.lab();
            e.br(MIR_BNE, Lwide_remains, e.r(e.t0), e.i(0));
            e.e2(MIR_MOV, e.r(e.t4), e.m(MIR_T_I64, e.L->nsm, e.cpu));
            e.e3(MIR_AND, e.r(e.t4), e.r(e.t4),
                 e.i(~static_cast<i64>(C::NSM_X87_NARROW)));
            e.e3(MIR_OR, e.r(e.t4), e.r(e.t4), e.i(C::NSM_X87_WIDE));
            e.e2(MIR_MOV, e.m(MIR_T_I64, e.L->nsm, e.cpu), e.r(e.t4));
            e.e2(MIR_MOV, e.r(e.gmask), e.r(e.t4));
            e.place(Lwide_remains);
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->ftop, e.cpu), e.r(e.t3));
            clear_c1();
            e.x87_last_opc = static_cast<u16>(e.X87_NOTE_PRESENT | ((op & 7u) << 8) | c.modrm);
            e.x87_last_eip = e.offs[e.k];
            e.x87_last_seg = -1;
            return true;
        }
        const bool exchange = c.ea.is_reg && op == 0xD9 && rf == 1;
        if (exchange) {
            const u32 sti = c.modrm & 7;
            e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_U8, e.L->ftop, e.cpu));
            e.e3(MIR_ADD, e.r(e.t4), e.r(e.t3), e.i(sti));
            e.e3(MIR_AND, e.r(e.t4), e.r(e.t4), e.i(7));
            e.e2(MIR_MOV, e.r(e.t0), e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t3));
            e.e2(MIR_MOV, e.r(e.t2), e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t4));
            MIR_label_t Lleft_nonempty = e.lab(), Lright_nonempty = e.lab();
            MIR_label_t Lleft_finite = e.lab(), Lright_finite = e.lab();
            e.br(MIR_BNE, Lleft_nonempty, e.r(e.t0), e.i(X87::TAG_empty));
            emit_x87_ci_bail(e, nb);
            e.place(Lleft_nonempty);
            e.br(MIR_BNE, Lright_nonempty, e.r(e.t2), e.i(X87::TAG_empty));
            emit_x87_ci_bail(e, nb);
            e.place(Lright_nonempty);
            e.br(MIR_BNE, Lleft_finite, e.r(e.t0), e.i(X87::TAG_special));
            emit_x87_narrow_snan_bail(e, nb, e.t3);
            e.place(Lleft_finite);
            e.br(MIR_BNE, Lright_finite, e.r(e.t2), e.i(X87::TAG_special));
            emit_x87_narrow_snan_bail(e, nb, e.t4);
            e.place(Lright_finite);

            e.e2(MIR_MOV, e.r(e.oa), e.i(1));
            e.e3(MIR_LSH, e.r(e.oa), e.r(e.oa), e.r(e.t3));
            e.e2(MIR_MOV, e.r(e.ob), e.i(1));
            e.e3(MIR_LSH, e.r(e.ob), e.r(e.ob), e.r(e.t4));
            e.e3(MIR_OR, e.r(e.t5), e.r(e.oa), e.r(e.ob));
            e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu));
            e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.r(e.t5));
            MIR_label_t Lnot_raw = e.lab();
            e.br(MIR_BEQ, Lnot_raw, e.r(e.t2), e.i(0));
            emit_x87_ci_bail(e, nb);
            e.place(Lnot_raw);

            e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U8, e.L->fwide, e.cpu));
            const auto move_active = [&](MIR_reg_t slot, MIR_reg_t width_slot,
                                         MIR_reg_t payload, bool store) {
                e.e3(MIR_URSH, e.r(e.oa), e.r(e.t5), e.r(width_slot));
                e.e3(MIR_AND, e.r(e.oa), e.r(e.oa), e.i(1));
                MIR_label_t Lwide = e.lab(), Ldone = e.lab();
                e.br(MIR_BNE, Lwide, e.r(e.oa), e.i(0));
                e.e3(MIR_LSH, e.r(e.ob), e.r(slot), e.i(2));
                const auto narrow = e.mi(MIR_T_U32, e.L->fst_f, e.cpu, e.ob);
                e.e2(MIR_MOV, store ? narrow : e.r(payload), store ? e.r(payload) : narrow);
                e.jmp(Ldone);
                e.place(Lwide);
                e.e3(MIR_LSH, e.r(e.ob), e.r(slot), e.i(3));
                const auto wide = e.mi(MIR_T_U64, e.L->fst_d, e.cpu, e.ob);
                e.e2(MIR_MOV, store ? wide : e.r(payload), store ? e.r(payload) : wide);
                e.place(Ldone);
            };
            move_active(e.t3, e.t3, e.t0, false);
            move_active(e.t4, e.t4, e.t2, false);
            move_active(e.t3, e.t4, e.t2, true);
            move_active(e.t4, e.t3, e.t0, true);

            e.e2(MIR_MOV, e.r(e.t0), e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t3));
            e.e2(MIR_MOV, e.r(e.t2), e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t4));
            e.e2(MIR_MOV, e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t3), e.r(e.t2));
            e.e2(MIR_MOV, e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t4), e.r(e.t0));

            const auto swap_mask_bits = [&](i64 offset) {
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, offset, e.cpu));
                e.e3(MIR_URSH, e.r(e.oa), e.r(e.t0), e.r(e.t3));
                e.e3(MIR_URSH, e.r(e.ob), e.r(e.t0), e.r(e.t4));
                e.e3(MIR_XOR, e.r(e.oa), e.r(e.oa), e.r(e.ob));
                e.e3(MIR_AND, e.r(e.oa), e.r(e.oa), e.i(1));
                MIR_label_t Lsame = e.lab();
                e.br(MIR_BEQ, Lsame, e.r(e.oa), e.i(0));
                e.e2(MIR_MOV, e.r(e.t2), e.i(1));
                e.e3(MIR_LSH, e.r(e.t2), e.r(e.t2), e.r(e.t3));
                e.e2(MIR_MOV, e.r(e.t5), e.i(1));
                e.e3(MIR_LSH, e.r(e.t5), e.r(e.t5), e.r(e.t4));
                e.e3(MIR_OR, e.r(e.t2), e.r(e.t2), e.r(e.t5));
                e.e3(MIR_XOR, e.r(e.t0), e.r(e.t0), e.r(e.t2));
                e.e2(MIR_MOV, e.m(MIR_T_U8, offset, e.cpu), e.r(e.t0));
                e.place(Lsame);
            };
            swap_mask_bits(e.L->fwide);
            swap_mask_bits(e.L->fmmx_raw_mask);

            e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U16, e.L->fsw, e.cpu));
            e.e3(MIR_AND, e.r(e.t5), e.r(e.t5),
                 e.i(~static_cast<i64>(X87::SW_C1)));
            e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fsw, e.cpu), e.r(e.t5));
            e.x87_last_opc = static_cast<u16>(e.X87_NOTE_PRESENT | ((op & 7u) << 8) | c.modrm);
            e.x87_last_eip = e.offs[e.k];
            e.x87_last_seg = -1;
            return true;
        }
        const bool load_reg = c.ea.is_reg && op == 0xD9 && rf == 0;
        if (load_reg) {
            // FLD ST(i) copies the source selected against the old TOP into (TOP-1)&7.
            const u32 sti = c.modrm & 7;
            e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_U8, e.L->ftop, e.cpu));
            e.e3(MIR_ADD, e.r(e.ob), e.r(e.t3), e.i(sti));
            e.e3(MIR_AND, e.r(e.ob), e.r(e.ob), e.i(7));
            e.e3(MIR_ADD, e.r(e.oa), e.r(e.t3), e.i(7));
            e.e3(MIR_AND, e.r(e.oa), e.r(e.oa), e.i(7));
            e.e2(MIR_MOV, e.r(e.t0), e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.oa));
            MIR_label_t Ldest_empty = e.lab();
            e.br(MIR_BEQ, Ldest_empty, e.r(e.t0), e.i(X87::TAG_empty));
            emit_x87_ci_bail(e, nb);
            e.place(Ldest_empty);
            e.e2(MIR_MOV, e.r(e.t0), e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.ob));
            MIR_label_t Lsource_nonempty = e.lab(), Lsource_finite = e.lab();
            e.br(MIR_BNE, Lsource_nonempty, e.r(e.t0), e.i(X87::TAG_empty));
            emit_x87_ci_bail(e, nb);
            e.place(Lsource_nonempty);
            e.br(MIR_BNE, Lsource_finite, e.r(e.t0), e.i(X87::TAG_special));
            emit_x87_narrow_snan_bail(e, nb, e.ob);
            e.place(Lsource_finite);
            e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu));
            e.e3(MIR_URSH, e.r(e.t2), e.r(e.t2), e.r(e.ob));
            e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(1));
            MIR_label_t Lnot_raw = e.lab();
            e.br(MIR_BEQ, Lnot_raw, e.r(e.t2), e.i(0));
            emit_x87_ci_bail(e, nb);
            e.place(Lnot_raw);

            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
            e.e3(MIR_URSH, e.r(e.t2), e.r(e.t0), e.r(e.ob));
            e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(1));
            MIR_label_t Lcopy_wide = e.lab(), Lcopy_done = e.lab();
            e.br(MIR_BNE, Lcopy_wide, e.r(e.t2), e.i(0));
            e.e3(MIR_LSH, e.r(e.t3), e.r(e.ob), e.i(2));
            e.e3(MIR_LSH, e.r(e.t4), e.r(e.oa), e.i(2));
            e.e2(MIR_MOV, e.r(e.t2), e.mi(MIR_T_U32, e.L->fst_f, e.cpu, e.t3));
            e.e2(MIR_MOV, e.mi(MIR_T_U32, e.L->fst_f, e.cpu, e.t4), e.r(e.t2));
            e.jmp(Lcopy_done);
            e.place(Lcopy_wide);
            e.e3(MIR_LSH, e.r(e.t3), e.r(e.ob), e.i(3));
            e.e3(MIR_LSH, e.r(e.t4), e.r(e.oa), e.i(3));
            e.e2(MIR_MOV, e.r(e.t2), e.mi(MIR_T_U64, e.L->fst_d, e.cpu, e.t3));
            e.e2(MIR_MOV, e.mi(MIR_T_U64, e.L->fst_d, e.cpu, e.t4), e.r(e.t2));
            e.place(Lcopy_done);
            e.e2(MIR_MOV, e.r(e.t2), e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.ob));
            e.e2(MIR_MOV, e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.oa), e.r(e.t2));

            const auto copy_mask_bit = [&](i64 offset) {
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, offset, e.cpu));
                e.e3(MIR_URSH, e.r(e.t2), e.r(e.t0), e.r(e.ob));
                e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(1));
                e.e2(MIR_MOV, e.r(e.t5), e.i(1));
                e.e3(MIR_LSH, e.r(e.t5), e.r(e.t5), e.r(e.oa));
                e.e3(MIR_XOR, e.r(e.t4), e.r(e.t5), e.i(-1));
                e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t4));
                e.e3(MIR_LSH, e.r(e.t2), e.r(e.t2), e.r(e.oa));
                e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.r(e.t2));
                e.e2(MIR_MOV, e.m(MIR_T_U8, offset, e.cpu), e.r(e.t0));
            };
            copy_mask_bit(e.L->fwide);
            copy_mask_bit(e.L->fmmx_raw_mask);
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->ftop, e.cpu), e.r(e.oa));
            clear_c1();
            e.x87_last_opc = static_cast<u16>(e.X87_NOTE_PRESENT | ((op & 7u) << 8) | c.modrm);
            e.x87_last_eip = e.offs[e.k];
            e.x87_last_seg = -1;
            return true;
        }
        const bool store_reg = c.ea.is_reg && op == 0xDD && (rf == 2 || rf == 3);
        if (store_reg) {
            // FST/FSTP ST(i) copies ST0 without conversion.
            const u32 sti = c.modrm & 7;
            e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_U8, e.L->ftop, e.cpu));
            e.e2(MIR_MOV, e.r(e.t0), e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t3));
            MIR_label_t Lnonempty = e.lab(), Lfinite = e.lab();
            e.br(MIR_BNE, Lnonempty, e.r(e.t0), e.i(X87::TAG_empty));
            emit_x87_ci_bail(e, nb);
            e.place(Lnonempty);
            e.br(MIR_BNE, Lfinite, e.r(e.t0), e.i(X87::TAG_special));
            emit_x87_narrow_snan_bail(e, nb, e.t3);
            e.place(Lfinite);
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu));
            e.e3(MIR_URSH, e.r(e.t2), e.r(e.t0), e.r(e.t3));
            e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(1));
            MIR_label_t Lnot_raw = e.lab();
            e.br(MIR_BEQ, Lnot_raw, e.r(e.t2), e.i(0));
            emit_x87_ci_bail(e, nb);
            e.place(Lnot_raw);

            e.e3(MIR_ADD, e.r(e.t4), e.r(e.t3), e.i(sti));
            e.e3(MIR_AND, e.r(e.t4), e.r(e.t4), e.i(7));
            if (sti) {
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
                e.e3(MIR_URSH, e.r(e.t2), e.r(e.t0), e.r(e.t3));
                e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(1));
                MIR_label_t Lcopy_wide = e.lab(), Lcopy_done = e.lab();
                e.br(MIR_BNE, Lcopy_wide, e.r(e.t2), e.i(0));
                e.e3(MIR_LSH, e.r(e.oa), e.r(e.t3), e.i(2));
                e.e3(MIR_LSH, e.r(e.ob), e.r(e.t4), e.i(2));
                e.e2(MIR_MOV, e.r(e.t2),
                     e.mi(MIR_T_U32, e.L->fst_f, e.cpu, e.oa));
                e.e2(MIR_MOV, e.mi(MIR_T_U32, e.L->fst_f, e.cpu, e.ob), e.r(e.t2));
                e.jmp(Lcopy_done);
                e.place(Lcopy_wide);
                e.e3(MIR_LSH, e.r(e.oa), e.r(e.t3), e.i(3));
                e.e3(MIR_LSH, e.r(e.ob), e.r(e.t4), e.i(3));
                e.e2(MIR_MOV, e.r(e.t2),
                     e.mi(MIR_T_U64, e.L->fst_d, e.cpu, e.oa));
                e.e2(MIR_MOV, e.mi(MIR_T_U64, e.L->fst_d, e.cpu, e.ob), e.r(e.t2));
                e.place(Lcopy_done);
                e.e2(MIR_MOV, e.r(e.t2),
                     e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t3));
                e.e2(MIR_MOV, e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t4), e.r(e.t2));
            }

            // FSTP ST(0): final state is empty.
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
            e.e3(MIR_URSH, e.r(e.t2), e.r(e.t0), e.r(e.t3));
            e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(1));
            e.e2(MIR_MOV, e.r(e.t5), e.i(1));
            e.e3(MIR_LSH, e.r(e.t5), e.r(e.t5), e.r(e.t4));
            e.e3(MIR_XOR, e.r(e.oa), e.r(e.t5), e.i(-1));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.oa));
            e.e3(MIR_LSH, e.r(e.t2), e.r(e.t2), e.r(e.t4));
            e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.r(e.t2));
            if (rf == 3) {
                emit_x87_retire_width(e, e.t3, e.t0, e.t5);
                e.e2(MIR_MOV, e.r(e.t5), e.i(1));
                e.e3(MIR_LSH, e.r(e.t5), e.r(e.t5), e.r(e.t3));
                e.e3(MIR_XOR, e.r(e.t5), e.r(e.t5), e.i(-1));
                e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t5));
            }
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fwide, e.cpu), e.r(e.t0));

            e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu));
            e.e2(MIR_MOV, e.r(e.t5), e.i(1));
            e.e3(MIR_LSH, e.r(e.t5), e.r(e.t5), e.r(e.t4));
            if (rf == 3) {
                e.e2(MIR_MOV, e.r(e.oa), e.i(1));
                e.e3(MIR_LSH, e.r(e.oa), e.r(e.oa), e.r(e.t3));
                e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.r(e.oa));
            }
            e.e3(MIR_XOR, e.r(e.t5), e.r(e.t5), e.i(-1));
            e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.r(e.t5));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu), e.r(e.t2));

            if (rf == 3) {
                e.e2(MIR_MOV, e.r(e.t5), e.i(X87::TAG_empty));
                e.e2(MIR_MOV, e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t3), e.r(e.t5));
                e.e3(MIR_ADD, e.r(e.t3), e.r(e.t3), e.i(1));
                e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(7));
                e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->ftop, e.cpu), e.r(e.t3));
            }
            MIR_label_t Lwide_remains = e.lab();
            e.br(MIR_BNE, Lwide_remains, e.r(e.t0), e.i(0));
            e.e2(MIR_MOV, e.r(e.t4), e.m(MIR_T_I64, e.L->nsm, e.cpu));
            e.e3(MIR_AND, e.r(e.t4), e.r(e.t4),
                 e.i(~static_cast<i64>(C::NSM_X87_NARROW)));
            e.e3(MIR_OR, e.r(e.t4), e.r(e.t4), e.i(C::NSM_X87_WIDE));
            e.e2(MIR_MOV, e.m(MIR_T_I64, e.L->nsm, e.cpu), e.r(e.t4));
            e.e2(MIR_MOV, e.r(e.gmask), e.r(e.t4));
            e.place(Lwide_remains);
            clear_c1(); // a register store rounds nothing: C1 = 0
            e.x87_last_opc = static_cast<u16>(e.X87_NOTE_PRESENT | ((op & 7u) << 8) | c.modrm);
            e.x87_last_eip = e.offs[e.k];
            e.x87_last_seg = -1;
            return true;
        }
        const bool sign_op = c.ea.is_reg && op == 0xD9 &&
                             (c.modrm == 0xE0 || c.modrm == 0xE1);
        if (sign_op) {
            // FCHS/FABS are exact bit operations.
            e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_U8, e.L->ftop, e.cpu));
            e.e2(MIR_MOV, e.r(e.t0), e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t3));
            MIR_label_t Lnonempty = e.lab(), Lfinite = e.lab();
            e.br(MIR_BNE, Lnonempty, e.r(e.t0), e.i(X87::TAG_empty));
            emit_x87_ci_bail(e, nb);
            e.place(Lnonempty);
            e.br(MIR_BNE, Lfinite, e.r(e.t0), e.i(X87::TAG_special));
            emit_x87_narrow_snan_bail(e, nb, e.t3);
            e.place(Lfinite);

            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U16, e.L->fwide, e.cpu));
            e.e3(MIR_URSH, e.r(e.t0), e.r(e.t0), e.r(e.t3));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(0x0101010101010101ll));
            MIR_label_t Lwide = e.lab(), Ldone = e.lab(), Lnot_narrow = e.lab();
            e.br(MIR_BNE, Lnot_narrow, e.r(e.t0), e.i(0));

            e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(2));
            e.e2(MIR_MOV, e.r(e.t2),
                 e.mi(MIR_T_U32, e.L->fst_f, e.cpu, e.t4));
            if (c.modrm == 0xE0)
                e.e3(MIR_XOR, e.r(e.t2), e.r(e.t2), e.i(0x80000000ll));
            else
                e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(0x7FFFFFFFll));
            e.e2(MIR_MOV, e.mi(MIR_T_U32, e.L->fst_f, e.cpu, e.t4),
                 e.r(e.t2));
            e.jmp(Ldone);

            e.place(Lnot_narrow);
            e.br(MIR_BEQ, Lwide, e.r(e.t0), e.i(1));
            emit_x87_ci_bail(e, nb);
            e.place(Lwide);
            e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(3));
            e.e2(MIR_MOV, e.r(e.t2),
                 e.mi(MIR_T_U64, e.L->fst_d, e.cpu, e.t4));
            if (c.modrm == 0xE0)
                e.e3(MIR_XOR, e.r(e.t2), e.r(e.t2),
                     e.i(static_cast<i64>(0x8000000000000000ull)));
            else
                e.e3(MIR_AND, e.r(e.t2), e.r(e.t2),
                     e.i(0x7FFFFFFFFFFFFFFFll));
            e.e2(MIR_MOV, e.mi(MIR_T_U64, e.L->fst_d, e.cpu, e.t4),
                 e.r(e.t2));
            e.place(Ldone);
            clear_c1(); // FCHS and FABS set C1 = 0

            e.x87_last_opc = static_cast<u16>(e.X87_NOTE_PRESENT | ((op & 7u) << 8) | c.modrm);
            e.x87_last_eip = e.offs[e.k];
            e.x87_last_seg = -1;
            return true;
        }
        const bool memory_compare = !c.ea.is_reg && (op == 0xD8 || op == 0xDC) &&
                                    (rf == X87::OP_cmp || rf == X87::OP_cmpp);
        const bool register_compare = c.ea.is_reg && (op == 0xD8 || op == 0xDC) &&
                                      (rf == X87::OP_cmp || rf == X87::OP_cmpp);
        const bool fcompp = c.ea.is_reg && op == 0xDE && c.modrm == 0xD9;
        if (memory_compare || register_compare || fcompp) {
            const auto require_runtime_slot = [&](MIR_reg_t slot) {
                e.e2(MIR_MOV, e.r(e.t0),
                     e.mi(MIR_T_U8, e.L->ftag, e.cpu, slot));
                MIR_label_t Lnonempty = e.lab(), Lfinite = e.lab();
                e.br(MIR_BNE, Lnonempty, e.r(e.t0), e.i(X87::TAG_empty));
                emit_x87_ci_bail(e, nb);
                e.place(Lnonempty);
                e.br(MIR_BNE, Lfinite, e.r(e.t0), e.i(X87::TAG_special));
                emit_x87_ci_bail(e, nb);
                e.place(Lfinite);
                e.e2(MIR_MOV, e.r(e.t0),
                     e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu));
                e.e3(MIR_URSH, e.r(e.t0), e.r(e.t0), e.r(slot));
                e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1));
                MIR_label_t Lnot_raw = e.lab();
                e.br(MIR_BEQ, Lnot_raw, e.r(e.t0), e.i(0));
                emit_x87_ci_bail(e, nb);
                e.place(Lnot_raw);
            };
            const auto load_runtime_slot = [&](MIR_reg_t slot, MIR_reg_t dst) {
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
                e.e3(MIR_URSH, e.r(e.t0), e.r(e.t0), e.r(slot));
                e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1));
                MIR_label_t Lwide = e.lab(), Lready = e.lab();
                e.br(MIR_BNE, Lwide, e.r(e.t0), e.i(0));
                e.e3(MIR_LSH, e.r(e.t4), e.r(slot), e.i(2));
                e.e2(MIR_FMOV, e.r(e.f32tmp),
                     e.mi(MIR_T_F, e.L->fst_f, e.cpu, e.t4));
                e.e2(MIR_F2D, e.r(dst), e.r(e.f32tmp));
                e.jmp(Lready);
                e.place(Lwide);
                e.e3(MIR_LSH, e.r(e.t4), e.r(slot), e.i(3));
                e.e2(MIR_DMOV, e.r(dst),
                     e.mi(MIR_T_D, e.L->fst_d, e.cpu, e.t4));
                e.place(Lready);
            };

            e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_U8, e.L->ftop, e.cpu));
            require_runtime_slot(e.t3);
            load_runtime_slot(e.t3, e.f64tmp);

            if (memory_compare) {
                const bool mem64 = op == 0xDC;
                const u32 seg = ea_seg(c);
                e.stage_cyc_extra = 10;
                emit_ea(e, c);
                e.x87_fault_opc = static_cast<u16>(e.X87_NOTE_PRESENT | ((op & 7u) << 8) | c.modrm);
                e.x87_fault_eip = e.offs[e.k];
                e.x87_fault_seg = static_cast<i32>(seg);
                e.x87_fault_ea = e.tea;
                mem_read(e, seg, e.tea, mem64 ? 8 : 4, e.t2, SK_CACHED);
                e.x87_fault_opc = 0;
                e.x87_fault_eip = 0;
                e.x87_fault_seg = -1;
                e.x87_fault_ea = {};
                e.stage_cyc_extra = 0;

                const i64 exp_mask = mem64 ? 0x7FF0000000000000ll : 0x7F800000ll;
                const i64 abs_mask = mem64 ? 0x7FFFFFFFFFFFFFFFll : 0x7FFFFFFFll;
                MIR_label_t Lfinite = e.lab(), Lnot_denorm = e.lab();
                e.e3(MIR_AND, e.r(e.t3), e.r(e.t2), e.i(exp_mask));
                e.br(MIR_BNE, Lfinite, e.r(e.t3), e.i(exp_mask));
                emit_x87_ci_bail(e, nb);
                e.place(Lfinite);
                e.e3(MIR_AND, e.r(e.t3), e.r(e.t2), e.i(abs_mask));
                e.br(MIR_BEQ, Lnot_denorm, e.r(e.t3), e.i(0));
                e.e3(MIR_AND, e.r(e.t0), e.r(e.t3), e.i(exp_mask));
                e.br(MIR_BNE, Lnot_denorm, e.r(e.t0), e.i(0));
                e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U16, e.L->fsw, e.cpu));
                e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.i(X87::SW_DE));
                e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fsw, e.cpu), e.r(e.t5));
                e.place(Lnot_denorm);

                if (mem64) {
                    e.e2(MIR_I2DB, e.r(e.f64cmp), e.r(e.t2));
                } else {
                    e.e2(MIR_I2FB, e.r(e.f32tmp), e.r(e.t2));
                    e.e2(MIR_F2D, e.r(e.f64cmp), e.r(e.f32tmp));
                }
                e.x87_last_seg = static_cast<i32>(seg);
                e.x87_data_valid = true;
                e.x87_data_seg = static_cast<i32>(seg);
                e.e2(MIR_MOV, e.r(e.xlea), e.r(e.tea));
            } else {
                const u32 sti = fcompp ? 1 : c.modrm & 7;
                e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_U8, e.L->ftop, e.cpu));
                e.e3(MIR_ADD, e.r(e.t4), e.r(e.t3), e.i(sti));
                e.e3(MIR_AND, e.r(e.t4), e.r(e.t4), e.i(7));
                require_runtime_slot(e.t4);
                load_runtime_slot(e.t4, e.f64cmp);
                e.x87_last_seg = -1;
            }

            e.emit_x87_comparison(true, e.f64tmp, e.f64cmp);
            e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U16, e.L->fsw, e.cpu));
            e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.i(~0x4700ll));
            e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.r(e.t0));
            e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fsw, e.cpu), e.r(e.t5));

            e.x87_last_opc = static_cast<u16>(e.X87_NOTE_PRESENT | ((op & 7u) << 8) | c.modrm);
            e.x87_last_eip = e.offs[e.k];
            const u32 pops = fcompp ? 2 : rf == X87::OP_cmpp ? 1 : 0;
            if (pops) {
                e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_U8, e.L->ftop, e.cpu));
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
                for (u32 n = 0; n < pops; n++) {
                    e.e3(MIR_ADD, e.r(e.t4), e.r(e.t3), e.i(n));
                    e.e3(MIR_AND, e.r(e.t4), e.r(e.t4), e.i(7));
                    e.e2(MIR_MOV, e.r(e.t5), e.i(X87::TAG_empty));
                    e.e2(MIR_MOV,
                         e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t4), e.r(e.t5));
                    emit_x87_retire_width(e, e.t4, e.t0, e.t2);
                    e.e2(MIR_MOV, e.r(e.t2), e.i(1));
                    e.e3(MIR_LSH, e.r(e.t2), e.r(e.t2), e.r(e.t4));
                    e.e3(MIR_XOR, e.r(e.t2), e.r(e.t2), e.i(-1));
                    e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t2));
                }
                e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fwide, e.cpu), e.r(e.t0));
                e.e3(MIR_ADD, e.r(e.t3), e.r(e.t3), e.i(pops));
                e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(7));
                e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->ftop, e.cpu), e.r(e.t3));

                e.e2(MIR_MOV, e.r(e.t4), e.m(MIR_T_I64, e.L->nsm, e.cpu));
                MIR_label_t Lwide_remains = e.lab(), Lguard_done = e.lab();
                e.br(MIR_BNE, Lwide_remains, e.r(e.t0), e.i(0));
                e.e3(MIR_AND, e.r(e.t4), e.r(e.t4),
                     e.i(~static_cast<i64>(C::NSM_X87_NARROW)));
                e.e3(MIR_OR, e.r(e.t4), e.r(e.t4), e.i(C::NSM_X87_WIDE));
                e.jmp(Lguard_done);
                e.place(Lwide_remains);
                e.e3(MIR_AND, e.r(e.t4), e.r(e.t4),
                     e.i(~static_cast<i64>(C::NSM_X87_WIDE)));
                e.e3(MIR_OR, e.r(e.t4), e.r(e.t4), e.i(C::NSM_X87_NARROW));
                e.place(Lguard_done);
                e.e2(MIR_MOV, e.m(MIR_T_I64, e.L->nsm, e.cpu), e.r(e.t4));
                e.e2(MIR_MOV, e.r(e.gmask), e.r(e.t4));
            }
            return true;
        }
        const bool arithmetic_rf = rf == X87::OP_add || rf == X87::OP_mul ||
                                   rf == X87::OP_sub || rf == X87::OP_subr ||
                                   rf == X87::OP_div || rf == X87::OP_divr;
        const bool register_arithmetic = c.ea.is_reg && arithmetic_rf &&
                                         (op == 0xD8 || op == 0xDC || op == 0xDE);
        if (register_arithmetic) {
            const u32 sti = c.modrm & 7;
            const bool is_sti = op == 0xDC || op == 0xDE;
            static const u8 rev[8] = {X87::OP_add, X87::OP_mul, X87::OP_cmp,
                                      X87::OP_cmpp, X87::OP_subr, X87::OP_sub,
                                      X87::OP_divr, X87::OP_div};
            const u32 aop = is_sti ? rev[rf] : rf;

            e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_U8, e.L->ftop, e.cpu));
            e.e3(MIR_ADD, e.r(e.t4), e.r(e.t3), e.i(sti));
            e.e3(MIR_AND, e.r(e.t4), e.r(e.t4), e.i(7));
            e.e2(MIR_MOV, e.r(e.oa), is_sti ? e.r(e.t4) : e.r(e.t3));
            e.e2(MIR_MOV, e.r(e.ob), is_sti ? e.r(e.t3) : e.r(e.t4));

            for (const MIR_reg_t slot : {e.oa, e.ob}) {
                e.e2(MIR_MOV, e.r(e.t0), e.mi(MIR_T_U8, e.L->ftag, e.cpu, slot));
                MIR_label_t Lnonempty = e.lab(), Lfinite = e.lab();
                e.br(MIR_BNE, Lnonempty, e.r(e.t0), e.i(X87::TAG_empty));
                emit_x87_ci_bail(e, nb);
                e.place(Lnonempty);
                e.br(MIR_BNE, Lfinite, e.r(e.t0), e.i(X87::TAG_special));
                emit_x87_ci_bail(e, nb);
                e.place(Lfinite);
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu));
                e.e3(MIR_URSH, e.r(e.t0), e.r(e.t0), e.r(slot));
                e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1));
                MIR_label_t Lnot_raw = e.lab();
                e.br(MIR_BEQ, Lnot_raw, e.r(e.t0), e.i(0));
                emit_x87_ci_bail(e, nb);
                e.place(Lnot_raw);
            }

            e.ensure_x87_host_control();
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
            const auto load_float = [&](MIR_reg_t slot, MIR_reg_t dst) {
                MIR_label_t Lwide_operand = e.lab(), Lloaded = e.lab();
                e.e3(MIR_URSH, e.r(e.t2), e.r(e.t0), e.r(slot));
                e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(1));
                e.br(MIR_BNE, Lwide_operand, e.r(e.t2), e.i(0));
                e.e3(MIR_LSH, e.r(e.t4), e.r(slot), e.i(2));
                e.e2(MIR_FMOV, e.r(dst), e.mi(MIR_T_F, e.L->fst_f, e.cpu, e.t4));
                e.jmp(Lloaded);
                e.place(Lwide_operand);
                e.e3(MIR_LSH, e.r(e.t4), e.r(slot), e.i(3));
                e.e2(MIR_DMOV, e.r(e.f64cmp), e.mi(MIR_T_D, e.L->fst_d, e.cpu, e.t4));
                e.e2(MIR_D2F, e.r(dst), e.r(e.f64cmp));
                e.place(Lloaded);
            };
            load_float(e.oa, e.fvt);
            load_float(e.ob, e.f32tmp);
            switch (aop) {
                case X87::OP_add:
                    e.e3(MIR_FADD, e.r(e.fvt), e.r(e.fvt), e.r(e.f32tmp)); break;
                case X87::OP_mul:
                    e.e3(MIR_FMUL, e.r(e.fvt), e.r(e.fvt), e.r(e.f32tmp)); break;
                case X87::OP_sub:
                    e.e3(MIR_FSUB, e.r(e.fvt), e.r(e.fvt), e.r(e.f32tmp)); break;
                case X87::OP_subr:
                    e.e3(MIR_FSUB, e.r(e.fvt), e.r(e.f32tmp), e.r(e.fvt)); break;
                case X87::OP_div:
                    e.e3(MIR_FDIV, e.r(e.fvt), e.r(e.fvt), e.r(e.f32tmp)); break;
                default:
                    e.e3(MIR_FDIV, e.r(e.fvt), e.r(e.f32tmp), e.r(e.fvt)); break;
            }
            e.e2(MIR_F2IB, e.r(e.t2), e.r(e.fvt));
            e.e3(MIR_AND, e.r(e.t3), e.r(e.t2), e.i(0x7FFFFFFFll));
            {
                MIR_label_t Lzero = e.lab(), Lnormal = e.lab(), Lcommit = e.lab();
                e.br(MIR_BEQ, Lzero, e.r(e.t3), e.i(0));
                e.e3(MIR_AND, e.r(e.t5), e.r(e.t3), e.i(0x7F800000ll));
                e.br(MIR_BNE, Lnormal, e.r(e.t5), e.i(0));
                emit_x87_ci_bail(e, nb);
                e.place(Lnormal);
                e.br(MIR_BNE, Lcommit, e.r(e.t5), e.i(0x7F800000ll));
                emit_x87_ci_bail(e, nb);
                e.place(Lzero);
                e.e2(MIR_MOV, e.r(e.t5), e.i(X87::TAG_zero));
                MIR_label_t Ltag = e.lab();
                e.jmp(Ltag);
                e.place(Lcommit);
                e.e2(MIR_MOV, e.r(e.t5), e.i(X87::TAG_valid));
                e.place(Ltag);
            }
            e.e3(MIR_LSH, e.r(e.t4), e.r(e.oa), e.i(2));
            e.e2(MIR_FMOV, e.mi(MIR_T_F, e.L->fst_f, e.cpu, e.t4), e.r(e.fvt));
            e.e2(MIR_MOV, e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.oa), e.r(e.t5));
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
            e.e2(MIR_MOV, e.r(e.t2), e.i(1));
            e.e3(MIR_LSH, e.r(e.t2), e.r(e.t2), e.r(e.oa));
            e.e3(MIR_XOR, e.r(e.t2), e.r(e.t2), e.i(-1));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t2));

            if (is_sti && op == 0xDE) {
                // DE arithmetic pops the old ST0 after committing ST(i). i==0: the just-written
                // result is discarded.
                e.e2(MIR_MOV, e.r(e.t5), e.i(X87::TAG_empty));
                e.e2(MIR_MOV, e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.ob), e.r(e.t5));
                emit_x87_retire_width(e, e.ob, e.t0, e.t2);
                e.e2(MIR_MOV, e.r(e.t2), e.i(1));
                e.e3(MIR_LSH, e.r(e.t2), e.r(e.t2), e.r(e.ob));
                e.e3(MIR_XOR, e.r(e.t2), e.r(e.t2), e.i(-1));
                e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t2));
                e.e3(MIR_ADD, e.r(e.t3), e.r(e.ob), e.i(1));
                e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(7));
                e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->ftop, e.cpu), e.r(e.t3));
            }
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fwide, e.cpu), e.r(e.t0));

            e.e2(MIR_MOV, e.r(e.t4), e.m(MIR_T_I64, e.L->nsm, e.cpu));
            MIR_label_t Lstill_wide = e.lab(), Lguard_done = e.lab();
            e.br(MIR_BNE, Lstill_wide, e.r(e.t0), e.i(0));
            e.e3(MIR_AND, e.r(e.t4), e.r(e.t4),
                 e.i(~static_cast<i64>(C::NSM_X87_NARROW)));
            e.e3(MIR_OR, e.r(e.t4), e.r(e.t4), e.i(C::NSM_X87_WIDE));
            e.jmp(Lguard_done);
            e.place(Lstill_wide);
            e.e3(MIR_AND, e.r(e.t4), e.r(e.t4),
                 e.i(~static_cast<i64>(C::NSM_X87_WIDE)));
            e.e3(MIR_OR, e.r(e.t4), e.r(e.t4), e.i(C::NSM_X87_NARROW));
            e.place(Lguard_done);
            e.e2(MIR_MOV, e.m(MIR_T_I64, e.L->nsm, e.cpu), e.r(e.t4));
            e.e2(MIR_MOV, e.r(e.gmask), e.r(e.t4));

            e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U16, e.L->fsw, e.cpu));
            e.e3(MIR_AND, e.r(e.t5), e.r(e.t5),
                 e.i(~static_cast<i64>(X87::SW_C1)));
            e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fsw, e.cpu), e.r(e.t5));
            e.x87_last_opc = static_cast<u16>(e.X87_NOTE_PRESENT | ((op & 7u) << 8) | c.modrm);
            e.x87_last_eip = e.offs[e.k];
            e.x87_last_seg = -1;
            return true;
        }
        if (c.ea.is_reg) return false;
        const bool arithmetic64 = op == 0xDC && rf != X87::OP_cmp &&
                                  rf != X87::OP_cmpp;
        const bool arithmetic32 = op == 0xD8 && rf != X87::OP_cmp &&
                                  rf != X87::OP_cmpp;
        const bool arithmetic_i32 = op == 0xDA && rf != X87::OP_cmp &&
                                    rf != X87::OP_cmpp;
        const bool arithmetic = arithmetic64 || arithmetic32 || arithmetic_i32;
        const bool load32 = op == 0xD9 && rf == 0;
        const bool load64 = op == 0xDD && rf == 0;
        const bool fild32 = op == 0xDB && rf == 0;
        const bool store32 = op == 0xD9 && (rf == 2 || rf == 3);
        const bool store64 = op == 0xDD && (rf == 2 || rf == 3);
        const bool fistp64 = op == 0xDF && rf == 7;
        if (!arithmetic && !load32 && !load64 && !fild32 && !store32 && !store64 &&
            !fistp64)
            return false;
        if (live_mask_unknown && !load32 && !load64 && !fild32 && !store64 && !fistp64 &&
            !arithmetic64 && !arithmetic32 && !arithmetic_i32 && !store32)
            return false;

        const u32 seg = ea_seg(c);
        const auto fault_note_begin = [&] {
            e.x87_fault_opc = static_cast<u16>(e.X87_NOTE_PRESENT | ((op & 7u) << 8) | c.modrm);
            e.x87_fault_eip = e.offs[e.k];
            e.x87_fault_seg = static_cast<i32>(seg);
            e.x87_fault_ea = e.tea;
        };
        const auto fault_note_end = [&] {
            e.x87_fault_opc = 0;
            e.x87_fault_eip = 0;
            e.x87_fault_seg = -1;
            e.x87_fault_ea = {};
        };
        const auto commit_note = [&] {
            e.x87_last_opc = static_cast<u16>(e.X87_NOTE_PRESENT | ((op & 7u) << 8) | c.modrm);
            e.x87_last_eip = e.offs[e.k];
            e.x87_last_seg = static_cast<i32>(seg);
            e.x87_data_valid = true;
            e.x87_data_seg = static_cast<i32>(seg);
            e.e2(MIR_MOV, e.r(e.xlea), e.r(e.tea));
        };
        const auto load_top_and_require = [&](bool special = false) {
            e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_U8, e.L->ftop, e.cpu));
            e.e2(MIR_MOV, e.r(e.t0), e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t3));
            MIR_label_t Lok = e.lab();
            e.br(MIR_BNE, Lok, e.r(e.t0), e.i(X87::TAG_empty));
            emit_x87_ci_bail(e, nb);
            e.place(Lok);
            MIR_label_t Lfinite = e.lab();
            e.br(MIR_BNE, Lfinite, e.r(e.t0), e.i(X87::TAG_special));
            if (special) emit_x87_narrow_snan_bail(e, nb, e.t3);
            else emit_x87_ci_bail(e, nb);
            e.place(Lfinite);
            // MMX has architectural ownership of a physical slot even though its x87 tag is valid.
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu));
            e.e3(MIR_URSH, e.r(e.t0), e.r(e.t0), e.r(e.t3));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1));
            MIR_label_t Lnot_raw = e.lab();
            e.br(MIR_BEQ, Lnot_raw, e.r(e.t0), e.i(0));
            emit_x87_ci_bail(e, nb);
            e.place(Lnot_raw);
        };

        if (load32) {
            e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_U8, e.L->ftop, e.cpu));
            e.e3(MIR_ADD, e.r(e.t3), e.r(e.t3), e.i(7));
            e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(7));
            e.e2(MIR_MOV, e.r(e.t0), e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t3));
            MIR_label_t Lempty = e.lab();
            e.br(MIR_BEQ, Lempty, e.r(e.t0), e.i(X87::TAG_empty));
            emit_x87_ci_bail(e, nb);
            e.place(Lempty);

            e.stage_cyc_extra = 10;
            emit_ea(e, c);
            fault_note_begin();
            mem_read(e, seg, e.tea, 4, e.t2, SK_CACHED);
            fault_note_end();
            e.stage_cyc_extra = 0;
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t2), e.i(0x7FFFFFFF));
            MIR_label_t Lzero = e.lab(), Lnonzero_exp = e.lab(), Lfinite = e.lab();
            e.br(MIR_BEQ, Lzero, e.r(e.t0), e.i(0));
            e.e3(MIR_AND, e.r(e.t4), e.r(e.t0), e.i(0x7F800000));
            e.br(MIR_BNE, Lnonzero_exp, e.r(e.t4), e.i(0));
            emit_x87_ci_bail(e, nb); // denormal
            e.place(Lnonzero_exp);
            e.br(MIR_BNE, Lfinite, e.r(e.t4), e.i(0x7F800000));
            emit_x87_ci_bail(e, nb); // infinity/NaN
            e.place(Lfinite);

            e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_U8, e.L->ftop, e.cpu));
            e.e3(MIR_ADD, e.r(e.t3), e.r(e.t3), e.i(7));
            e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(7));
            e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(2));
            e.e2(MIR_MOV, e.mi(MIR_T_U32, e.L->fst_f, e.cpu, e.t4), e.r(e.t2));
            e.e2(MIR_MOV, e.r(e.t5), e.i(X87::TAG_valid));
            e.e2(MIR_MOV, e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t3), e.r(e.t5));
            MIR_label_t Ltag_done = e.lab();
            e.jmp(Ltag_done);
            e.place(Lzero);
            e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_U8, e.L->ftop, e.cpu));
            e.e3(MIR_ADD, e.r(e.t3), e.r(e.t3), e.i(7));
            e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(7));
            e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(2));
            e.e2(MIR_MOV, e.mi(MIR_T_U32, e.L->fst_f, e.cpu, e.t4), e.r(e.t2));
            e.e2(MIR_MOV, e.r(e.t5), e.i(X87::TAG_zero));
            e.e2(MIR_MOV, e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t3), e.r(e.t5));
            e.place(Ltag_done);

            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu));
            e.e2(MIR_MOV, e.r(e.t4), e.i(1));
            e.e3(MIR_LSH, e.r(e.t4), e.r(e.t4), e.r(e.t3));
            e.e3(MIR_XOR, e.r(e.t5), e.r(e.t4), e.i(-1));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t5));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu), e.r(e.t0));
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t5));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fwide, e.cpu), e.r(e.t0));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->ftop, e.cpu), e.r(e.t3));
            clear_c1();
            commit_note();
            return true;
        }

        if (load64) {
            // A finite binary64 load is exact.
            e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_U8, e.L->ftop, e.cpu));
            e.e3(MIR_ADD, e.r(e.t3), e.r(e.t3), e.i(7));
            e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(7));
            e.e2(MIR_MOV, e.r(e.t0), e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t3));
            MIR_label_t Lempty = e.lab();
            e.br(MIR_BEQ, Lempty, e.r(e.t0), e.i(X87::TAG_empty));
            emit_x87_ci_bail(e, nb);
            e.place(Lempty);

            e.stage_cyc_extra = 10;
            emit_ea(e, c);
            fault_note_begin();
            mem_read(e, seg, e.tea, 8, e.t2, SK_CACHED);
            e.e2(MIR_MOV, e.r(e.oa), e.r(e.t2));
            fault_note_end();
            e.stage_cyc_extra = 0;

            e.e3(MIR_AND, e.r(e.t0), e.r(e.oa),
                 e.i(0x7FFFFFFFFFFFFFFFll));
            MIR_label_t Lzero = e.lab(), Lnormal_exp = e.lab(), Lfinite = e.lab();
            e.br(MIR_BEQ, Lzero, e.r(e.t0), e.i(0));
            e.e3(MIR_AND, e.r(e.t2), e.r(e.t0),
                 e.i(0x7FF0000000000000ll));
            e.br(MIR_BNE, Lnormal_exp, e.r(e.t2), e.i(0));
            emit_x87_ci_bail(e, nb); // binary64 denormal
            e.place(Lnormal_exp);
            e.br(MIR_BNE, Lfinite, e.r(e.t2),
                 e.i(0x7FF0000000000000ll));
            emit_x87_ci_bail(e, nb); // infinity or NaN
            e.place(Lfinite);

            e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_U8, e.L->ftop, e.cpu));
            e.e3(MIR_ADD, e.r(e.t3), e.r(e.t3), e.i(7));
            e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(7));
            e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(3));
            e.e2(MIR_MOV, e.mi(MIR_T_U64, e.L->fst_d, e.cpu, e.t4), e.r(e.oa));
            e.e2(MIR_MOV, e.r(e.t5), e.i(X87::TAG_valid));
            MIR_label_t Ltag_done = e.lab();
            e.jmp(Ltag_done);
            e.place(Lzero);
            e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_U8, e.L->ftop, e.cpu));
            e.e3(MIR_ADD, e.r(e.t3), e.r(e.t3), e.i(7));
            e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(7));
            e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(3));
            e.e2(MIR_MOV, e.mi(MIR_T_U64, e.L->fst_d, e.cpu, e.t4), e.r(e.oa));
            e.e2(MIR_MOV, e.r(e.t5), e.i(X87::TAG_zero));
            e.place(Ltag_done);
            e.e2(MIR_MOV, e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t3), e.r(e.t5));

            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu));
            e.e2(MIR_MOV, e.r(e.t4), e.i(1));
            e.e3(MIR_LSH, e.r(e.t4), e.r(e.t4), e.r(e.t3));
            e.e3(MIR_XOR, e.r(e.t5), e.r(e.t4), e.i(-1));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t5));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu), e.r(e.t0));
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
            e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.r(e.t4));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fwide, e.cpu), e.r(e.t0));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->ftop, e.cpu), e.r(e.t3));
            e.e2(MIR_MOV, e.r(e.t4), e.m(MIR_T_I64, e.L->nsm, e.cpu));
            e.e3(MIR_AND, e.r(e.t4), e.r(e.t4),
                 e.i(~static_cast<i64>(C::NSM_X87_WIDE)));
            e.e3(MIR_OR, e.r(e.t4), e.r(e.t4), e.i(C::NSM_X87_NARROW));
            e.e2(MIR_MOV, e.m(MIR_T_I64, e.L->nsm, e.cpu), e.r(e.t4));
            e.e2(MIR_MOV, e.r(e.gmask), e.r(e.t4));
            clear_c1();
            commit_note();
            return true;
        }

        if (fild32) {
            // FILD m32 is exact and therefore may create a value which FP32 cannot represent.
            e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_U8, e.L->ftop, e.cpu));
            e.e3(MIR_ADD, e.r(e.t3), e.r(e.t3), e.i(7));
            e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(7));
            e.e2(MIR_MOV, e.r(e.t0), e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t3));
            MIR_label_t Lempty = e.lab();
            e.br(MIR_BEQ, Lempty, e.r(e.t0), e.i(X87::TAG_empty));
            emit_x87_ci_bail(e, nb);
            e.place(Lempty);

            e.stage_cyc_extra = 10;
            emit_ea(e, c);
            fault_note_begin();
            mem_read(e, seg, e.tea, 4, e.t2, SK_CACHED);
            fault_note_end();
            e.stage_cyc_extra = 0;
            e.e2(MIR_EXT32, e.r(e.t2), e.r(e.t2));
            e.e2(MIR_I2D, e.r(e.f64tmp), e.r(e.t2));
            e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_U8, e.L->ftop, e.cpu));
            e.e3(MIR_ADD, e.r(e.t3), e.r(e.t3), e.i(7));
            e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(7));
            e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(3));
            e.e2(MIR_DMOV, e.mi(MIR_T_D, e.L->fst_d, e.cpu, e.t4), e.r(e.f64tmp));
            MIR_label_t Lnonzero = e.lab(), Ltag_done = e.lab();
            e.br(MIR_BNE, Lnonzero, e.r(e.t2), e.i(0));
            e.e2(MIR_MOV, e.r(e.t5), e.i(X87::TAG_zero));
            e.jmp(Ltag_done);
            e.place(Lnonzero);
            e.e2(MIR_MOV, e.r(e.t5), e.i(X87::TAG_valid));
            e.place(Ltag_done);
            e.e2(MIR_MOV, e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t3), e.r(e.t5));

            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu));
            e.e2(MIR_MOV, e.r(e.t4), e.i(1));
            e.e3(MIR_LSH, e.r(e.t4), e.r(e.t4), e.r(e.t3));
            e.e3(MIR_XOR, e.r(e.t5), e.r(e.t4), e.i(-1));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t5));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu), e.r(e.t0));
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
            e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.r(e.t4));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fwide, e.cpu), e.r(e.t0));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->ftop, e.cpu), e.r(e.t3));
            e.e2(MIR_MOV, e.r(e.t4), e.m(MIR_T_I64, e.L->nsm, e.cpu));
            e.e3(MIR_AND, e.r(e.t4), e.r(e.t4),
                 e.i(~static_cast<i64>(C::NSM_X87_WIDE)));
            e.e3(MIR_OR, e.r(e.t4), e.r(e.t4), e.i(C::NSM_X87_NARROW));
            e.e2(MIR_MOV, e.m(MIR_T_I64, e.L->nsm, e.cpu), e.r(e.t4));
            e.e2(MIR_MOV, e.r(e.gmask), e.r(e.t4));
            clear_c1();
            commit_note();
            return true;
        }

        const auto classify_result = [&](bool wide, MIR_reg_t result, MIR_reg_t a, MIR_reg_t b) {
            const i64 exponent = wide ? 0x7FF0000000000000ll : 0x7F800000ll;
            e.e2(wide ? MIR_D2IB : MIR_F2IB, e.r(e.t2), e.r(result));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t2), e.i(wide ? 0x7FFFFFFFFFFFFFFFll : 0x7FFFFFFFll));
            MIR_label_t Lzero = e.lab(), Lspecial = e.lab(), Ltagged = e.lab();
            e.br(MIR_BEQ, Lzero, e.r(e.t0), e.i(0));
            e.e3(MIR_AND, e.r(e.t5), e.r(e.t0), e.i(exponent));
            e.br(MIR_BEQ, Lspecial, e.r(e.t5), e.i(0));
            e.br(MIR_BEQ, Lspecial, e.r(e.t5), e.i(exponent));
            e.e2(MIR_MOV, e.r(e.t5), e.i(X87::TAG_valid));
            e.jmp(Ltagged);
            e.place(Lspecial);
            emit_x87_special_status(e, nb, wide, e.t0, a, b,
                                    rf == X87::OP_div ? b : rf == X87::OP_divr ? a : MIR_NON_VAR);
            e.e2(MIR_MOV, e.r(e.t5), e.i(X87::TAG_special));
            if (!wide) {
                e.e3(MIR_AND, e.r(e.t2), e.r(e.t0), e.i(exponent));
                e.br(MIR_BNE, Ltagged, e.r(e.t2), e.i(0));
                e.e2(MIR_MOV, e.r(e.t5), e.i(X87::TAG_valid));
            }
            e.jmp(Ltagged);
            e.place(Lzero);
            e.e2(MIR_MOV, e.r(e.t5), e.i(X87::TAG_zero));
            e.place(Ltagged);
        };

        if (arithmetic32 || arithmetic_i32) {
            // Only ST0 participates.
            e.stage_cyc_extra = 10;
            emit_ea(e, c);
            fault_note_begin();
            mem_read(e, seg, e.tea, 4, e.oa, SK_CACHED);
            fault_note_end();
            e.stage_cyc_extra = 0;
            if (!arithmetic_i32) {
                e.e3(MIR_AND, e.r(e.t0), e.r(e.oa), e.i(0x7FFFFFFF));
                MIR_label_t Lsource_zero = e.lab(), Lsource_nonzero_exp = e.lab();
                MIR_label_t Lsource_ok = e.lab();
                e.br(MIR_BEQ, Lsource_zero, e.r(e.t0), e.i(0));
                e.e3(MIR_AND, e.r(e.t2), e.r(e.t0), e.i(0x7F800000));
                e.br(MIR_BNE, Lsource_nonzero_exp, e.r(e.t2), e.i(0));
                emit_x87_ci_bail(e, nb);
                e.place(Lsource_nonzero_exp);
                e.br(MIR_BNE, Lsource_ok, e.r(e.t2), e.i(0x7F800000));
                emit_x87_ci_bail(e, nb);
                e.place(Lsource_ok);
                e.place(Lsource_zero);
            }

            load_top_and_require(true);
            e.ensure_x87_host_control();
            const bool may_narrow = live_mask_unknown || !(live_mask & 1);
            const bool may_wide = live_mask_unknown || (live_mask & 1);
            MIR_label_t Lwide = e.lab(), Lcommitted = e.lab();
            if (may_narrow && may_wide) {
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
                e.e3(MIR_URSH, e.r(e.t0), e.r(e.t0), e.r(e.t3));
                e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1));
                e.br(MIR_BNE, Lwide, e.r(e.t0), e.i(0));
            }
            const auto compute_commit = [&](MIR_reg_t a) {
                if (arithmetic_i32) {
                    e.e2(MIR_EXT32, e.r(e.t2), e.r(e.oa));
                    e.e2(MIR_I2F, e.r(e.f32tmp), e.r(e.t2));
                } else {
                    e.e2(MIR_I2FB, e.r(e.f32tmp), e.r(e.oa));
                }
                switch (rf) {
                    case X87::OP_add: e.e3(MIR_FADD, e.r(e.fvu), e.r(e.fvt), e.r(e.f32tmp)); break;
                    case X87::OP_mul: e.e3(MIR_FMUL, e.r(e.fvu), e.r(e.fvt), e.r(e.f32tmp)); break;
                    case X87::OP_sub: e.e3(MIR_FSUB, e.r(e.fvu), e.r(e.fvt), e.r(e.f32tmp)); break;
                    case X87::OP_subr: e.e3(MIR_FSUB, e.r(e.fvu), e.r(e.f32tmp), e.r(e.fvt)); break;
                    case X87::OP_div: e.e3(MIR_FDIV, e.r(e.fvu), e.r(e.fvt), e.r(e.f32tmp)); break;
                    default: e.e3(MIR_FDIV, e.r(e.fvu), e.r(e.f32tmp), e.r(e.fvt)); break;
                }
                classify_result(false, e.fvu, a, e.f32tmp);
                e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(2));
                e.e2(MIR_FMOV, e.mi(MIR_T_F, e.L->fst_f, e.cpu, e.t4), e.r(e.fvu));
                e.e2(MIR_MOV, e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t3), e.r(e.t5));
            };
            if (may_narrow) {
                e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(2));
                e.e2(MIR_FMOV, e.r(e.fvt), e.mi(MIR_T_F, e.L->fst_f, e.cpu, e.t4));
                compute_commit(e.fvt);
                if (may_wide) e.jmp(Lcommitted);
            }
            if (may_wide) {
                e.place(Lwide);
                e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(3));
                e.e2(MIR_DMOV, e.r(e.f64cmp), e.mi(MIR_T_D, e.L->fst_d, e.cpu, e.t4));
                e.e2(MIR_D2F, e.r(e.fvt), e.r(e.f64cmp));
                compute_commit(e.f64cmp);
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
                e.e2(MIR_MOV, e.r(e.t2), e.i(1));
                e.e3(MIR_LSH, e.r(e.t2), e.r(e.t2), e.r(e.t3));
                e.e3(MIR_XOR, e.r(e.t2), e.r(e.t2), e.i(-1));
                e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t2));
                e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fwide, e.cpu), e.r(e.t0));
                e.br(MIR_BNE, Lcommitted, e.r(e.t0), e.i(0));
                e.e2(MIR_MOV, e.r(e.t4), e.m(MIR_T_I64, e.L->nsm, e.cpu));
                e.e3(MIR_AND, e.r(e.t4), e.r(e.t4), e.i(~static_cast<i64>(C::NSM_X87_NARROW)));
                e.e3(MIR_OR, e.r(e.t4), e.r(e.t4), e.i(C::NSM_X87_WIDE));
                e.e2(MIR_MOV, e.m(MIR_T_I64, e.L->nsm, e.cpu), e.r(e.t4));
                e.e2(MIR_MOV, e.r(e.gmask), e.r(e.t4));
            }
            e.place(Lcommitted);
            clear_c1();
            commit_note();
            return true;
        }

        if (arithmetic) {
            load_top_and_require(true);
            e.stage_cyc_extra = 10;
            emit_ea(e, c);
            fault_note_begin();
            mem_read(e, seg, e.tea, arithmetic64 ? 8 : 4, e.t2, SK_CACHED);
            e.e2(MIR_MOV, e.r(e.oa), e.r(e.t2));
            fault_note_end();
            e.stage_cyc_extra = 0;

            // Every i32 source is finite and exactly representable.
            const i64 source_exp = arithmetic64 ? 0x7FF0000000000000ll : 0x7F800000ll;
            if (!arithmetic_i32) {
                e.e3(MIR_AND, e.r(e.t0), e.r(e.oa), e.i(source_exp));
                MIR_label_t Lsource_finite = e.lab();
                e.br(MIR_BNE, Lsource_finite, e.r(e.t0), e.i(source_exp));
                emit_x87_ci_bail(e, nb);
                e.place(Lsource_finite);
            }

            if (arithmetic64) {
                e.e2(MIR_I2DB, e.r(e.f64tmp), e.r(e.oa));
            } else if (arithmetic_i32) {
                e.e2(MIR_EXT32, e.r(e.t2), e.r(e.oa));
                e.e2(MIR_I2D, e.r(e.f64tmp), e.r(e.t2));
            } else {
                e.e2(MIR_I2FB, e.r(e.f32tmp), e.r(e.oa));
                e.e2(MIR_F2D, e.r(e.f64tmp), e.r(e.f32tmp));
            }
            e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_U8, e.L->ftop, e.cpu));
            if (live_mask_unknown) {
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
                e.e2(MIR_MOV, e.r(e.t2), e.i(1));
                e.e3(MIR_LSH, e.r(e.t2), e.r(e.t2), e.r(e.t3));
                e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t2));
                MIR_label_t Lwide = e.lab(), Lready = e.lab();
                e.br(MIR_BNE, Lwide, e.r(e.t0), e.i(0));
                e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(2));
                e.e2(MIR_FMOV, e.r(e.f32tmp),
                     e.mi(MIR_T_F, e.L->fst_f, e.cpu, e.t4));
                e.e2(MIR_F2D, e.r(e.f64cmp), e.r(e.f32tmp));
                e.jmp(Lready);
                e.place(Lwide);
                e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(3));
                e.e2(MIR_DMOV, e.r(e.f64cmp),
                     e.mi(MIR_T_D, e.L->fst_d, e.cpu, e.t4));
                e.place(Lready);
            } else if (live_mask & 1) {
                e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(3));
                e.e2(MIR_DMOV, e.r(e.f64cmp),
                     e.mi(MIR_T_D, e.L->fst_d, e.cpu, e.t4));
            } else {
                e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(2));
                e.e2(MIR_FMOV, e.r(e.f32tmp),
                     e.mi(MIR_T_F, e.L->fst_f, e.cpu, e.t4));
                e.e2(MIR_F2D, e.r(e.f64cmp), e.r(e.f32tmp));
            }
            e.ensure_x87_host_control();
            switch (rf) {
                case X87::OP_add:
                    e.e3(MIR_DADD, e.r(e.f64res), e.r(e.f64cmp), e.r(e.f64tmp));
                    break;
                case X87::OP_mul:
                    e.e3(MIR_DMUL, e.r(e.f64res), e.r(e.f64cmp), e.r(e.f64tmp));
                    break;
                case X87::OP_sub:
                    e.e3(MIR_DSUB, e.r(e.f64res), e.r(e.f64cmp), e.r(e.f64tmp));
                    break;
                case X87::OP_subr:
                    e.e3(MIR_DSUB, e.r(e.f64res), e.r(e.f64tmp), e.r(e.f64cmp));
                    break;
                case X87::OP_div:
                    e.e3(MIR_DDIV, e.r(e.f64res), e.r(e.f64cmp), e.r(e.f64tmp));
                    break;
                default:
                    e.e3(MIR_DDIV, e.r(e.f64res), e.r(e.f64tmp), e.r(e.f64cmp));
                    break;
            }
            classify_result(true, e.f64res, e.f64cmp, e.f64tmp);

            e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_U8, e.L->ftop, e.cpu));
            e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(3));
            e.e2(MIR_DMOV, e.mi(MIR_T_D, e.L->fst_d, e.cpu, e.t4), e.r(e.f64res));
            e.e2(MIR_MOV, e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t3), e.r(e.t5));
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
            e.e2(MIR_MOV, e.r(e.t2), e.i(1));
            e.e3(MIR_LSH, e.r(e.t2), e.r(e.t2), e.r(e.t3));
            e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.r(e.t2));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fwide, e.cpu), e.r(e.t0));
            e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_I64, e.L->nsm, e.cpu));
            e.e3(MIR_AND, e.r(e.t3), e.r(e.t3),
                 e.i(~static_cast<i64>(C::NSM_X87_WIDE)));
            e.e3(MIR_OR, e.r(e.t3), e.r(e.t3), e.i(C::NSM_X87_NARROW));
            e.e2(MIR_MOV, e.m(MIR_T_I64, e.L->nsm, e.cpu), e.r(e.t3));
            e.e2(MIR_MOV, e.r(e.gmask), e.r(e.t3));
            commit_note();
            // Source-denormal status update.
            if (!arithmetic_i32) {
                MIR_label_t Lnot_denorm = e.lab();
                const i64 source_abs = arithmetic64
                                           ? 0x7FFFFFFFFFFFFFFFll : 0x7FFFFFFFll;
                e.e3(MIR_AND, e.r(e.t3), e.r(e.oa), e.i(source_abs));
                e.br(MIR_BEQ, Lnot_denorm, e.r(e.t3), e.i(0));
                e.e3(MIR_AND, e.r(e.t0), e.r(e.t3), e.i(source_exp));
                e.br(MIR_BNE, Lnot_denorm, e.r(e.t0), e.i(0));
                e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U16, e.L->fsw, e.cpu));
                e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.i(X87::SW_DE));
                e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fsw, e.cpu), e.r(e.t5));
                e.place(Lnot_denorm);
            }
            clear_c1();
            return true;
        }

        if (fistp64) {
            e.stage_cyc_extra = 10;
            emit_ea(e, c);
            fault_note_begin();
            mem_write_resolve(e, seg, e.tea, 8);
            fault_note_end();
            load_top_and_require();

            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
            e.e2(MIR_MOV, e.r(e.t2), e.i(1));
            e.e3(MIR_LSH, e.r(e.t2), e.r(e.t2), e.r(e.t3));
            e.e3(MIR_AND, e.r(e.t4), e.r(e.t0), e.r(e.t2));
            MIR_label_t Lwide = e.lab(), Lvalue = e.lab();
            e.br(MIR_BNE, Lwide, e.r(e.t4), e.i(0));
            e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(2));
            e.e2(MIR_FMOV, e.r(e.f32tmp),
                 e.mi(MIR_T_F, e.L->fst_f, e.cpu, e.t4));
            e.e2(MIR_F2D, e.r(e.f64cmp), e.r(e.f32tmp));
            e.jmp(Lvalue);
            e.place(Lwide);
            e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(3));
            e.e2(MIR_DMOV, e.r(e.f64cmp),
                 e.mi(MIR_T_D, e.L->fst_d, e.cpu, e.t4));
            e.place(Lvalue);

            const auto load_bound = [&](i64 bits) {
                e.e2(MIR_MOV, e.r(e.t2), e.i(bits));
                e.e2(MIR_I2DB, e.r(e.f64tmp), e.r(e.t2));
            };
            MIR_label_t Llow_ok = e.lab(), Lhigh_ok = e.lab();
            load_bound(static_cast<i64>(0xC3E0000000000000ull)); // -2^63
            e.e3(MIR_DLT, e.r(e.t0), e.r(e.f64cmp), e.r(e.f64tmp));
            e.br(MIR_BEQ, Llow_ok, e.r(e.t0), e.i(0));
            emit_x87_ci_bail(e, nb);
            e.place(Llow_ok);
            load_bound(static_cast<i64>(0x43E0000000000000ull)); // +2^63, exclusive
            e.e3(MIR_DLT, e.r(e.t0), e.r(e.f64cmp), e.r(e.f64tmp));
            e.br(MIR_BNE, Lhigh_ok, e.r(e.t0), e.i(0));
            emit_x87_ci_bail(e, nb);
            e.place(Lhigh_ok);

            // Doubles of 2^52 and more are integral already.
            const auto fraction = sse_reg(e, "fistp_fraction", 0, MIR_T_D);
            const auto half = sse_reg(e, "fistp_half", 0, MIR_T_D);
            e.e2(MIR_D2I, e.r(e.ores), e.r(e.f64cmp));
            e.e2(MIR_I2D, e.r(e.f64tmp), e.r(e.ores));
            e.e3(MIR_DEQ, e.r(e.t0), e.r(e.f64cmp), e.r(e.f64tmp));
            MIR_label_t Lexact = e.lab(), Lnearest = e.lab(), Ldown = e.lab(), Lup = e.lab();
            MIR_label_t Lrounded = e.lab();
            e.br(MIR_BNE, Lexact, e.r(e.t0), e.i(0));
            e.e2(MIR_MOV, e.r(e.t4), e.m(MIR_T_U16, e.L->fcw, e.cpu));
            e.e3(MIR_AND, e.r(e.t4), e.r(e.t4), e.i(0x0C00));
            e.br(MIR_BEQ, Lnearest, e.r(e.t4), e.i(0));
            e.br(MIR_BEQ, Ldown, e.r(e.t4), e.i(0x0400));
            e.br(MIR_BEQ, Lup, e.r(e.t4), e.i(0x0800));
            e.jmp(Lrounded); // RC=chop: _ftol's FLDCW

            e.place(Ldown);
            e.e3(MIR_DLT, e.r(e.t0), e.r(e.f64cmp), e.r(e.f64tmp));
            e.br(MIR_BEQ, Lrounded, e.r(e.t0), e.i(0));
            e.e3(MIR_SUB, e.r(e.ores), e.r(e.ores), e.i(1));
            e.jmp(Lrounded);

            e.place(Lup);
            e.e3(MIR_DLT, e.r(e.t0), e.r(e.f64tmp), e.r(e.f64cmp));
            e.br(MIR_BEQ, Lrounded, e.r(e.t0), e.i(0));
            e.e3(MIR_ADD, e.r(e.ores), e.r(e.ores), e.i(1));
            e.jmp(Lrounded);

            e.place(Lnearest);
            e.e2(MIR_MOV, e.r(e.t2), e.i(static_cast<i64>(0x3FE0000000000000ull))); // 0.5
            e.e2(MIR_I2DB, e.r(half), e.r(e.t2));
            MIR_label_t Lnearest_neg = e.lab(), Lnearest_test = e.lab();
            MIR_label_t Lnearest_adjust = e.lab(), Lnearest_inc = e.lab();
            e.e3(MIR_DLT, e.r(e.t0), e.r(e.f64cmp), e.r(e.f64tmp));
            e.br(MIR_BNE, Lnearest_neg, e.r(e.t0), e.i(0));
            e.e3(MIR_DSUB, e.r(fraction), e.r(e.f64cmp), e.r(e.f64tmp));
            e.jmp(Lnearest_test);
            e.place(Lnearest_neg);
            e.e3(MIR_DSUB, e.r(fraction), e.r(e.f64tmp), e.r(e.f64cmp));
            e.place(Lnearest_test);
            e.e3(MIR_DLT, e.r(e.t0), e.r(half), e.r(fraction));
            e.br(MIR_BNE, Lnearest_adjust, e.r(e.t0), e.i(0));
            e.e3(MIR_DEQ, e.r(e.t0), e.r(half), e.r(fraction));
            e.br(MIR_BEQ, Lrounded, e.r(e.t0), e.i(0));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.ores), e.i(1));
            e.br(MIR_BEQ, Lrounded, e.r(e.t0), e.i(0));
            e.place(Lnearest_adjust);
            e.e3(MIR_DLT, e.r(e.t0), e.r(e.f64cmp), e.r(e.f64tmp));
            e.br(MIR_BEQ, Lnearest_inc, e.r(e.t0), e.i(0));
            e.e3(MIR_SUB, e.r(e.ores), e.r(e.ores), e.i(1));
            e.jmp(Lrounded);
            e.place(Lnearest_inc);
            e.e3(MIR_ADD, e.r(e.ores), e.r(e.ores), e.i(1));

            // Inexact: PE latches; C1 when the result is numerically above the input (chop of a
            // negative fraction rounds upward toward zero).
            e.place(Lrounded);
            e.e2(MIR_I2D, e.r(e.f64tmp), e.r(e.ores));
            e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U16, e.L->fsw, e.cpu));
            e.e3(MIR_AND, e.r(e.t5), e.r(e.t5),
                 e.i(~static_cast<i64>(X87::SW_C1)));
            e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.i(X87::SW_PE));
            e.e3(MIR_DLT, e.r(e.t0), e.r(e.f64cmp), e.r(e.f64tmp));
            MIR_label_t Lstatus = e.lab();
            e.br(MIR_BEQ, Lstatus, e.r(e.t0), e.i(0));
            e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.i(X87::SW_C1));
            e.jmp(Lstatus);

            e.place(Lexact);
            e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U16, e.L->fsw, e.cpu));
            e.e3(MIR_AND, e.r(e.t5), e.r(e.t5),
                 e.i(~static_cast<i64>(X87::SW_C1)));
            e.place(Lstatus);
            e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fsw, e.cpu), e.r(e.t5));
            e.x87_c1_pending = false;

            commit_note();
            mem_write_commit(e, 8, e.ores);
            e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_U8, e.L->ftop, e.cpu));
            e.e2(MIR_MOV, e.r(e.t5), e.i(X87::TAG_empty));
            e.e2(MIR_MOV, e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t3), e.r(e.t5));
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
            emit_x87_retire_width(e, e.t3, e.t0, e.t2);
            e.e2(MIR_MOV, e.r(e.t2), e.i(1));
            e.e3(MIR_LSH, e.r(e.t2), e.r(e.t2), e.r(e.t3));
            e.e3(MIR_XOR, e.r(e.t2), e.r(e.t2), e.i(-1));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t2));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fwide, e.cpu), e.r(e.t0));
            MIR_label_t Lwide_remains = e.lab();
            e.br(MIR_BNE, Lwide_remains, e.r(e.t0), e.i(0));
            e.e2(MIR_MOV, e.r(e.t4), e.m(MIR_T_I64, e.L->nsm, e.cpu));
            e.e3(MIR_AND, e.r(e.t4), e.r(e.t4),
                 e.i(~static_cast<i64>(C::NSM_X87_NARROW)));
            e.e3(MIR_OR, e.r(e.t4), e.r(e.t4), e.i(C::NSM_X87_WIDE));
            e.e2(MIR_MOV, e.m(MIR_T_I64, e.L->nsm, e.cpu), e.r(e.t4));
            e.e2(MIR_MOV, e.r(e.gmask), e.r(e.t4));
            e.place(Lwide_remains);
            e.e3(MIR_ADD, e.r(e.t3), e.r(e.t3), e.i(1));
            e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(7));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->ftop, e.cpu), e.r(e.t3));
            e.stage_cyc_extra = 0;
            return true;
        }

        if (store32 && !live_mask_unknown && !(live_mask & 1)) {
            e.stage_cyc_extra = 10;
            emit_ea(e, c);
            fault_note_begin();
            mem_write_resolve(e, seg, e.tea, 4);
            fault_note_end();
            load_top_and_require(true);
            e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(2));
            e.e2(MIR_MOV, e.r(e.ores),
                 e.mi(MIR_T_U32, e.L->fst_f, e.cpu, e.t4));
            clear_c1();
            commit_note();
            mem_write_commit(e, 4, e.ores);
            if (rf == 3) {
                e.e2(MIR_MOV, e.r(e.t5), e.i(X87::TAG_empty));
                e.e2(MIR_MOV, e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t3), e.r(e.t5));
                e.e3(MIR_ADD, e.r(e.t3), e.r(e.t3), e.i(1));
                e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(7));
                e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->ftop, e.cpu), e.r(e.t3));
            }
            e.stage_cyc_extra = 0;
            return true;
        }

        if (store32) {
            e.stage_cyc_extra = 10;
            emit_ea(e, c);
            fault_note_begin();
            mem_write_resolve(e, seg, e.tea, 4);
            fault_note_end();
            load_top_and_require(true);
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
            e.e2(MIR_MOV, e.r(e.t2), e.i(1));
            e.e3(MIR_LSH, e.r(e.t2), e.r(e.t2), e.r(e.t3));
            e.e3(MIR_AND, e.r(e.t4), e.r(e.t0), e.r(e.t2));
            MIR_label_t Lwide = e.lab(), Lcommit = e.lab();
            e.br(MIR_BNE, Lwide, e.r(e.t4), e.i(0));
            if (live_mask_unknown) {
                e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(2));
                e.e2(MIR_MOV, e.r(e.ores),
                     e.mi(MIR_T_U32, e.L->fst_f, e.cpu, e.t4));
                clear_c1();
                e.jmp(Lcommit);
            } else {
                emit_x87_ci_bail(e, nb);
            }
            e.place(Lwide);
            e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(3));
            e.e2(MIR_DMOV, e.r(e.f64tmp),
                 e.mi(MIR_T_D, e.L->fst_d, e.cpu, e.t4));
            emit_x87_store32_conversion(e);

            e.place(Lcommit);
            commit_note();
            mem_write_commit(e, 4, e.ores);
            if (rf == 3) {
                e.e2(MIR_MOV, e.r(e.t5), e.i(X87::TAG_empty));
                e.e2(MIR_MOV, e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t3), e.r(e.t5));
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
                emit_x87_retire_width(e, e.t3, e.t0, e.t2);
                e.e2(MIR_MOV, e.r(e.t2), e.i(1));
                e.e3(MIR_LSH, e.r(e.t2), e.r(e.t2), e.r(e.t3));
                e.e3(MIR_XOR, e.r(e.t2), e.r(e.t2), e.i(-1));
                e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t2));
                e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fwide, e.cpu), e.r(e.t0));
                MIR_label_t Lwide_remains = e.lab();
                e.br(MIR_BNE, Lwide_remains, e.r(e.t0), e.i(0));
                e.e2(MIR_MOV, e.r(e.t4), e.m(MIR_T_I64, e.L->nsm, e.cpu));
                e.e3(MIR_AND, e.r(e.t4), e.r(e.t4),
                     e.i(~static_cast<i64>(C::NSM_X87_NARROW)));
                e.e3(MIR_OR, e.r(e.t4), e.r(e.t4), e.i(C::NSM_X87_WIDE));
                e.e2(MIR_MOV, e.m(MIR_T_I64, e.L->nsm, e.cpu), e.r(e.t4));
                e.e2(MIR_MOV, e.r(e.gmask), e.r(e.t4));
                e.place(Lwide_remains);
                e.e3(MIR_ADD, e.r(e.t3), e.r(e.t3), e.i(1));
                e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(7));
                e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->ftop, e.cpu), e.r(e.t3));
            }
            e.stage_cyc_extra = 0;
            return true;
        }

        e.stage_cyc_extra = 10;
        emit_ea(e, c);
        fault_note_begin();
        mem_write_resolve(e, seg, e.tea, 8);
        fault_note_end();
        load_top_and_require(true);
        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
        e.e2(MIR_MOV, e.r(e.t2), e.i(1));
        e.e3(MIR_LSH, e.r(e.t2), e.r(e.t2), e.r(e.t3));
        e.e3(MIR_AND, e.r(e.t4), e.r(e.t0), e.r(e.t2));
        MIR_label_t Lwide = e.lab(), Lpayload = e.lab();
        e.br(MIR_BNE, Lwide, e.r(e.t4), e.i(0));
        e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(2));
        e.e2(MIR_FMOV, e.r(e.f32tmp),
             e.mi(MIR_T_F, e.L->fst_f, e.cpu, e.t4));
        e.e2(MIR_F2D, e.r(e.f64tmp), e.r(e.f32tmp));
        e.jmp(Lpayload);
        e.place(Lwide);
        e.e3(MIR_LSH, e.r(e.t4), e.r(e.t3), e.i(3));
        e.e2(MIR_DMOV, e.r(e.f64tmp),
             e.mi(MIR_T_D, e.L->fst_d, e.cpu, e.t4));
        e.place(Lpayload);
        e.e2(MIR_D2IB, e.r(e.ores), e.r(e.f64tmp));
        commit_note();
        clear_c1();
        mem_write_commit(e, 8, e.ores);
        if (rf == 3) {
            e.e2(MIR_MOV, e.r(e.t5), e.i(X87::TAG_empty));
            e.e2(MIR_MOV, e.mi(MIR_T_U8, e.L->ftag, e.cpu, e.t3), e.r(e.t5));
            emit_x87_retire_width(e, e.t3, e.t0, e.t5);
            e.e3(MIR_XOR, e.r(e.t2), e.r(e.t2), e.i(-1));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t2));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fwide, e.cpu), e.r(e.t0));
            MIR_label_t Lwide_remains = e.lab();
            e.br(MIR_BNE, Lwide_remains, e.r(e.t0), e.i(0));
            e.e2(MIR_MOV, e.r(e.t4), e.m(MIR_T_I64, e.L->nsm, e.cpu));
            e.e3(MIR_AND, e.r(e.t4), e.r(e.t4),
                 e.i(~static_cast<i64>(C::NSM_X87_NARROW)));
            e.e3(MIR_OR, e.r(e.t4), e.r(e.t4), e.i(C::NSM_X87_WIDE));
            e.e2(MIR_MOV, e.m(MIR_T_I64, e.L->nsm, e.cpu), e.r(e.t4));
            e.e2(MIR_MOV, e.r(e.gmask), e.r(e.t4));
            e.place(Lwide_remains);
            e.e3(MIR_ADD, e.r(e.t3), e.r(e.t3), e.i(1));
            e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(7));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->ftop, e.cpu), e.r(e.t3));
        }
        e.stage_cyc_extra = 0;
        return true;
    }

    static bool x87_fast_eligible(state *st, const cell_t &c) {
        if (!st->x87fast) return false;
        const u8 op = c.opcode;
        if (op < 0xD8 || op > 0xDF) return false;
        if (st->x87inline && st->x87precision == X87::core::NATIVE_FP32 &&
            x87_inline_kind(c) == XI_FISTP64)
            return true;
        if (st->x87inline && st->x87precision == X87::core::NATIVE_FP32 &&
            op == 0xD9 && c.ea.is_reg &&
            (c.modrm == 0xD0 || (c.modrm >= 0xE8 && c.modrm <= 0xEE)))
            return true;
        if (x87_status_inline_eligible(c)) return true;
        u32 size;
        bool store;
        return x87_fast_kind(c, size, store) != 0;
    }
