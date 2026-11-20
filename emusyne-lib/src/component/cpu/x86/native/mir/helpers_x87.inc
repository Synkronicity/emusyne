
    enum : u32 {
        XK_ARITH_ST0R = 1, // D8 reg / DC cmp reg
        XK_ARITH_STI, // DC/DE reg
        XK_FCOMPP, // DE D9
        XK_FUCOMPP, // DA E9
        XK_FLD_ST, // D9 C0+i
        XK_FXCH, // D9 C8+i
        XK_FST_ST, // DD D0+i / D8+i (pop)
        XK_FUCOM, // DD E0+i / E8+i (pop)
        XK_FCHS, // D9 E0
        XK_FABS, // D9 E1
        XK_FTST, // D9 E4
        XK_FFREE, // DD C0+i
        XK_MEM_FIRST,
        XK_ARITH_F32 = XK_MEM_FIRST, // D8 mem
        XK_ARITH_F64, // DC mem
        XK_ARITH_I32, // DA mem
        XK_ARITH_I16, // DE mem
        XK_FLD_F32, // D9 /0
        XK_FLD_F64, // DD /0
        XK_FILD16, // DF /0
        XK_FILD32, // DB /0
        XK_FILD64, // DF /5
        XK_FST_F32, // D9 /2,/3 pop
        XK_FST_F64, // DD /2,/3 pop
        XK_FIST16, // DF /2,/3 pop
        XK_FIST32, // DB /2,/3 pop
        XK_FLDCW, // D9 /5
    };
#ifdef PC_CI_NATIVE_CCALL_PROFILE
    enum : u8 {
        XFR_NONE,
        XFR_BLOCK_NOT_INLINE,
        XFR_CW_DIRTY,
        XFR_KIND_UNSUPPORTED,
        XFR_INLINE_REJECTED,
        XFR_WIDE_KNOWN,
        XFR_WIDE_UNKNOWN,
        XFR_WIDE_DIRECT,
        XFR_COUNT,
    };
#endif
    static constexpr u32 xk_pack(u32 kind, u32 rf, u32 i, bool pop, u32 seg, u32 op, u32 m) {
        return kind | (rf << 8) | (i << 11) | (pop ? 1u << 14 : 0u) | (seg << 15) |
               ((((op & 7u) << 8) | m) << 18);
    }

    // The last-instruction bookkeeping every wait-form x87 instruction performs, guest-visible
    // through FSTENV/FSAVE.
    static void x87_note(C *c, u64 packed, u32 eip, bool is_mem, u32 off) {
        const bool lin = !((c->regs.CR0 & 1) && !c->regs.F.VM);
        c->fpu.opcode = static_cast<u16>((packed >> 18) & 0x7FF);
        c->fpu.ins_sel = c->regs.CS;
        c->fpu.ins_off = lin ? c->segd[SEG_CS].base + eip : eip;
        if (is_mem) {
            const u32 seg = (packed >> 15) & 7;
            c->fpu.data_off = lin ? c->segd[seg].base + off : off;
            c->fpu.data_sel = seg == SEG_ES ? c->regs.ES
                              : seg == SEG_CS             ? c->regs.CS
                              : seg == SEG_SS             ? c->regs.SS
                              : seg == SEG_DS             ? c->regs.DS
                              : seg == SEG_FS             ? c->regs.FS
                                              : c->regs.GS;
        }
    }

    template<bool PublishNote>
    static u64 h_x87_reg(C *c, u64 packed, u64 eip) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_X87_REG);
#endif
#ifdef PC_CI_NATIVE_CCALL_PROFILE
        S(c)->x87fast_exec[packed & 0xFF]++;
        S(c)->x87fast_rf_exec[(packed & 0xFF) * 8 + ((packed >> 8) & 7)]++;
        S(c)->x87fast_fallback_exec[(packed >> 29) & 7]++;
        S(c)->x87fast_reason_kind_exec[((packed >> 29) & 7) * 256 +
                                      (packed & 0xFF)]++;
#endif
        if constexpr (PublishNote)
            x87_note(c, packed, static_cast<u32>(eip), false, 0);
        auto &fpu = c->fpu;
        struct wide_admission_scope {
            C *cpu;
            bool was_narrow;
            ~wide_admission_scope() {
                if (was_narrow != (cpu->fpu.native_wide_mask == 0))
                    cpu->native_mask_refresh();
            }
        } wide_scope{c, fpu.native_wide_mask == 0};
        const u32 rf = (packed >> 8) & 7;
        const u32 i = (packed >> 11) & 7;
        const bool pop = (packed >> 14) & 1;
        switch (packed & 0xFF) {
            case XK_ARITH_ST0R: {
                X87::core::value b;
                fpu.read(i, b);
                c->fpu_op_st0(rf, b);
                return 0;
            }
            case XK_ARITH_STI: c->fpu_op_sti(rf, i, pop); return 0;
            case XK_FCOMPP: case XK_FUCOMPP: {
                X87::core::value a, b;
                fpu.read(0, a);
                fpu.read(1, b);
                fpu.compare(a, b, (packed & 0xFF) == XK_FUCOMPP);
                fpu.pop();
                fpu.pop();
                return 0;
            }
            case XK_FLD_ST: {
                X87::core::value v;
                const bool wide = fpu.native_bank_wide((fpu.top + i) & 7);
                fpu.read(i, v); // read before the push: the source index shifts with TOP
                fpu.load_push(v, wide);
                return 0;
            }
            case XK_FXCH: fpu.exchange_checked(i); return 0;
            case XK_FST_ST: {
                fpu.clear_c1();
                X87::core::value v;
                const bool wide = fpu.native_bank_wide(fpu.top);
                fpu.read(0, v);
                fpu.set(i, v, wide);
                if (pop) fpu.pop();
                return 0;
            }
            case XK_FUCOM: {
                X87::core::value a, b;
                fpu.read(0, a);
                fpu.read(i, b);
                fpu.compare(a, b, true);
                if (pop) fpu.pop();
                return 0;
            }
            case XK_FCHS: {
                fpu.clear_c1();
                X87::core::value v;
                const bool wide = fpu.native_bank_wide(fpu.top);
                if (fpu.read(0, v)) fpu.set(0, fpu.negate(v), wide);
                return 0;
            }
            case XK_FABS: {
                fpu.clear_c1();
                X87::core::value v;
                const bool wide = fpu.native_bank_wide(fpu.top);
                if (fpu.read(0, v)) fpu.set(0, fpu.absolute(v), wide);
                return 0;
            }
            case XK_FTST: { X87::core::value v; fpu.read(0, v); fpu.compare(v, fpu.zero_value(false), false); return 0; }
            case XK_FFREE: fpu.release(i); return 0;
            default: return 0;
        }
    }

    template<bool PublishNote>
    static u64 h_x87_mem(C *c, u64 packed, u64 eip_ea, u64 val) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_X87_MEM);
#endif
        const u32 kind = packed & 0xFF;
#ifdef PC_CI_NATIVE_CCALL_PROFILE
        S(c)->x87fast_exec[kind]++;
        S(c)->x87fast_rf_exec[kind * 8 + ((packed >> 8) & 7)]++;
        S(c)->x87fast_fallback_exec[(packed >> 29) & 7]++;
        S(c)->x87fast_reason_kind_exec[((packed >> 29) & 7) * 256 + kind]++;
#endif
        const u32 eip = static_cast<u32>(eip_ea >> 32), off = static_cast<u32>(eip_ea);
        const u32 rf = (packed >> 8) & 7;
        if constexpr (PublishNote) {
            if (kind != XK_FLDCW)
                x87_note(c, packed, eip, true, off);
        }
        auto &fpu = c->fpu;
        struct wide_admission_scope {
            C *cpu;
            bool was_narrow;
            ~wide_admission_scope() {
                if (was_narrow != (cpu->fpu.native_wide_mask == 0))
                    cpu->native_mask_refresh();
            }
        } wide_scope{c, fpu.native_wide_mask == 0};
        switch (kind) {
            case XK_ARITH_F32: c->fpu_op_st0(rf, fpu.from_f32_note(static_cast<u32>(val))); break;
            case XK_ARITH_F64: c->fpu_op_st0(rf, fpu.from_f64_note(val), true); break;
            case XK_ARITH_I32: c->fpu_op_st0(rf, fpu.from_i32(static_cast<i32>(val))); return 0;
            case XK_ARITH_I16: c->fpu_op_st0(rf, fpu.from_i32(static_cast<i16>(val))); return 0;
            case XK_FLD_F32: fpu.load_push(fpu.from_f32_note(static_cast<u32>(val))); return 0;
            case XK_FLD_F64: fpu.load_push(fpu.from_f64_note(val), true); return 0;
            case XK_FILD16: fpu.load_push(fpu.from_i32(static_cast<i16>(val))); return 0;
            // Integer loads, like real loads, are not rounded by the x87 precision-control
            // field. FILD16 is always exactly representable in binary32.
            case XK_FILD32: fpu.load_push(fpu.from_i32(static_cast<i32>(val)), true); return 0;
            case XK_FILD64: fpu.load_push(fpu.from_i64(static_cast<i64>(val)), true); return 0;
            case XK_FST_F32: {
                X87::core::value v;
                fpu.read(0, v);
                return fpu.to_f32(v);
            }
            case XK_FST_F64: {
                X87::core::value v;
                fpu.read(0, v);
                return fpu.to_f64(v);
            }
            case XK_FIST16: {
                X87::core::value v;
                fpu.read(0, v);
                return static_cast<u16>(fpu.to_int(v, false, 16));
            }
            case XK_FIST32: {
                X87::core::value v;
                fpu.read(0, v);
                return static_cast<u32>(fpu.to_int(v, false, 32));
            }
            case XK_FLDCW:
            {
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                const u64 before = c->native_x87_control_admission_class(c->native_state_mask);
#endif
                fpu.set_cw(static_cast<u16>(val));
                c->native_mask_refresh();
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                const bool changed = before !=
                    c->native_x87_control_admission_class(c->native_state_mask);
                return changed;
#else
                return 0;
#endif
            }
            default: return 0;
        }
        return 0;
    }

    static u64 h_x87_spill32(C *c, u64 slot, u64 bits) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_X87_SPILL_ONE);
#endif
#ifdef PC_CI_NATIVE_CCALL_PROFILE
        S(c)->x87_spill_slots++;
#endif
        const f32 value = X87::core::native_f32(static_cast<u32>(bits));
        c->fpu.native_bank_set(slot & 7, static_cast<f64>(value));
        return 0;
    }

    static u64 h_x87_spill64(C *c, u64 slot, u64 bits) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_X87_SPILL_ONE);
#endif
#ifdef PC_CI_NATIVE_CCALL_PROFILE
        S(c)->x87_spill_slots++;
#endif
        f64 value;
        memcpy(&value, &bits, sizeof(value));
        c->fpu.native_bank_set(slot & 7, value);
        return 0;
    }

    static u64 h_x87_spill_all32(C *c, u64 mask, u64 b0, u64 b1, u64 b2, u64 b3,
                                  u64 b4, u64 b5, u64 b6, u64 b7) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_X87_SPILL_ALL);
#endif
#ifdef PC_CI_NATIVE_CCALL_PROFILE
        S(c)->x87_spill_slots += static_cast<u64>(__builtin_popcount(static_cast<u32>(mask)));
#endif
        const u64 bits[8] = {b0, b1, b2, b3, b4, b5, b6, b7};
        const u32 top = c->fpu.top;
        for (u32 k = 0; k < 8; k++)
            if (mask & (1u << k)) {
                const f32 value = X87::core::native_f32(static_cast<u32>(bits[k]));
                c->fpu.native_bank_set((top + k) & 7, static_cast<f64>(value));
            }
        return 0;
    }

    static u64 h_x87_spill_all64(C *c, u64 mask, u64 b0, u64 b1, u64 b2, u64 b3,
                                  u64 b4, u64 b5, u64 b6, u64 b7) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_X87_SPILL_ALL);
#endif
#ifdef PC_CI_NATIVE_CCALL_PROFILE
        S(c)->x87_spill_slots += static_cast<u64>(__builtin_popcount(static_cast<u32>(mask)));
#endif
        const u64 bits[8] = {b0, b1, b2, b3, b4, b5, b6, b7};
        const u32 top = c->fpu.top;
        for (u32 k = 0; k < 8; k++) {
            if (!(mask & (1u << k))) continue;
            f64 value;
            memcpy(&value, &bits[k], sizeof(value));
            c->fpu.native_bank_set((top + k) & 7, value);
        }
        return 0;
    }

    static u64 h_x87_note_inline(C *c, u64 packed, u64 eip, u64 off) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_X87_NOTE);
#endif
        x87_note(c, packed, static_cast<u32>(eip), (packed >> 63) != 0,
                 static_cast<u32>(off));
        return 0;
    }
