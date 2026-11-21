    static void fx_publish_banks(ectx &e) {
        e.x87_spill(false, true);
        e.mmx_spill(false);
        for (auto &slot : e.xs) { slot.res = ectx::XS_UNKNOWN; slot.dirty = false; }
        e.vtop_valid = false; e.x87_last_opc = 0; e.x87_data_valid = false; e.x87_data_seg = -1;
        e.mmx_ready = false;
        e.xmm_spill(false); e.xmm_forget(); e.xmm_bank_written = true;
    }

    static MIR_reg_t fx_physical(ectx &e, MIR_reg_t top, u32 n) {
        const auto p = sse_reg(e, "fx_physical", n);
        e.e3(MIR_ADD, e.r(p), e.r(top), e.i(n));
        e.e3(MIR_AND, e.r(p), e.r(p), e.i(7));
        return p;
    }

    static void fx_widen(ectx &e, MIR_reg_t p, MIR_reg_t lo, MIR_reg_t hi, bool narrow,
                         MIR_label_t rare) {
        const u32 frac = narrow ? 23 : 52, bias = narrow ? 127 : 1023;
        const u64 fracmask = (u64{1} << frac) - 1, expmask = narrow ? 255 : 2047;
        const auto zero = e.lab(), done = e.lab();
        e.e3(MIR_LSH, e.r(e.t0), e.r(p), e.i(narrow ? 2 : 3));
        e.e2(MIR_MOV, e.r(lo), e.mi(narrow ? MIR_T_U32 : MIR_T_U64,
            narrow ? e.L->fst_f : e.L->fst_d, e.cpu, e.t0));
        e.e3(MIR_URSH, e.r(hi), e.r(lo), e.i(narrow ? 16 : 48));
        e.e3(MIR_AND, e.r(hi), e.r(hi), e.i(0x8000));
        e.e3(MIR_URSH, e.r(e.t1), e.r(lo), e.i(frac));
        e.e3(MIR_AND, e.r(e.t1), e.r(e.t1), e.i(expmask));
        e.e3(MIR_AND, e.r(lo), e.r(lo), e.i(fracmask));
        e.br(MIR_BEQ, rare, e.r(e.t1), e.i(expmask));
        e.br(MIR_BEQ, zero, e.r(e.t1), e.i(0));
        e.e3(MIR_ADD, e.r(e.t1), e.r(e.t1), e.i(16383 - bias));
        e.e3(MIR_OR, e.r(hi), e.r(hi), e.r(e.t1));
        e.e3(MIR_LSH, e.r(lo), e.r(lo), e.i(63 - frac));
        e.e3(MIR_OR, e.r(lo), e.r(lo), e.i(INT64_MIN));
        e.jmp(done); e.place(zero);
        e.br(MIR_BNE, rare, e.r(lo), e.i(0));
        e.place(done);
    }

    static void fx_round(ectx &e, MIR_reg_t value, MIR_reg_t sign, MIR_reg_t rc, u32 shift) {
        const u64 half = u64{1} << (shift - 1), mask = (half << 1) - 1;
        const auto nearest = e.lab(), up = e.lab(), increment = e.lab(), done = e.lab();
        e.e3(MIR_AND, e.r(e.t0), e.r(value), e.i(mask));
        e.e3(MIR_URSH, e.r(value), e.r(value), e.i(shift));
        e.br(MIR_BEQ, done, e.r(e.t0), e.i(0));
        e.br(MIR_BEQ, nearest, e.r(rc), e.i(0));
        e.br(MIR_BEQ, done, e.r(rc), e.i(3));
        e.br(MIR_BEQ, up, e.r(rc), e.i(2));
        e.br(MIR_BNE, increment, e.r(sign), e.i(0)); e.jmp(done);
        e.place(up); e.br(MIR_BEQ, increment, e.r(sign), e.i(0)); e.jmp(done);
        e.place(nearest); e.br(MIR_UBGT, increment, e.r(e.t0), e.i(half));
        e.br(MIR_UBLT, done, e.r(e.t0), e.i(half));
        e.e3(MIR_AND, e.r(e.t1), e.r(value), e.i(1));
        e.br(MIR_BEQ, done, e.r(e.t1), e.i(0));
        e.place(increment); e.e3(MIR_ADD, e.r(value), e.r(value), e.i(1));
        e.place(done);
    }

    static void fx_restore_mask(ectx &e, MIR_reg_t cw, MIR_reg_t wide) {
        const auto masked = e.lab(), pc_done = e.lab(), narrow = e.lab(), done = e.lab();
        constexpr u64 changed = C::NSM_FP_MASKED | C::NSM_FP32 | C::NSM_FP64 |
                              C::NSM_X87_NARROW | C::NSM_X87_WIDE;
        e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U64, e.L->nsm, e.cpu));
        e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.i(changed));
        e.e3(MIR_AND, e.r(e.t0), e.r(cw), e.i(0x3f));
        e.br(MIR_BEQ, masked, e.r(e.t0), e.i(0x3f)); e.jmp(pc_done);
        e.place(masked); e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.i(~C::NSM_FP_MASKED));
        if (e.st->x87precision == X87::core::NATIVE_MIXED) {
            const auto pc32 = e.lab();
            e.e3(MIR_AND, e.r(e.t0), e.r(cw), e.i(0x300));
            e.br(MIR_BEQ, pc32, e.r(e.t0), e.i(0));
            e.br(MIR_BEQ, pc_done, e.r(e.t0), e.i(0x100));
            e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.i(~C::NSM_FP64)); e.jmp(pc_done);
            e.place(pc32); e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.i(~C::NSM_FP32));
        }
        e.place(pc_done); e.br(MIR_BEQ, narrow, e.r(wide), e.i(0));
        e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.i(~C::NSM_X87_WIDE)); e.jmp(done);
        e.place(narrow); e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.i(~C::NSM_X87_NARROW));
        e.place(done); e.e2(MIR_MOV, e.m(MIR_T_U64, e.L->nsm, e.cpu), e.r(e.t5));
        e.e2(MIR_MOV, e.r(e.gmask), e.r(e.t5));
    }

    static void emit_fxstate(ectx &e, const cell_t &c) {
        const bool restore = ((c.modrm >> 3) & 7) == 1;
        if (c.ea.is_reg || c.rep || !c.osize32 || c.has_lock) {
            emit_indexed_ci_bail(e, e.nb, e.k); return;
        }
        e.req |= C::NSM_FPU_OK | C::NSM_CS32;
        fx_publish_banks(e);
        const auto rare = e.lab(), done = e.lab();
        const auto address = sse_address(e, c), top = sse_reg(e, "fx_top"),
                   has_sse = sse_reg(e, "fx_sse");
        sse_alignment(e, c, address, 15, rare);
        e.e2(MIR_MOV, e.r(has_sse), e.m(MIR_T_U32, e.L->cr4, e.cpu));
        e.e3(MIR_AND, e.r(has_sse), e.r(has_sse), e.i(1u << 9));
        std::array<MIR_reg_t, 64> image{};
        for (u32 n = 0; n < 64; ++n) {
            image[n] = sse_reg(e, "fx_image", n);
            if (restore) {
                e.e3(MIR_ADDS, e.r(e.tea), e.r(address), e.i(n * 8));
                mem_read(e, ea_seg(c), e.tea, 8, image[n], SK_CACHED);
            } else e.e2(MIR_MOV, e.r(image[n]), e.i(0));
        }
        if (!restore) {
            e.e2(MIR_MOV, e.r(top), e.m(MIR_T_U8, e.L->ftop, e.cpu));
            e.e2(MIR_MOV, e.r(image[0]), e.m(MIR_T_U16, e.L->fcw, e.cpu));
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U16, e.L->fsw, e.cpu));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(0xc7ff));
            e.e3(MIR_LSH, e.r(e.t1), e.r(top), e.i(11));
            e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.r(e.t1));
            e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(16));
            e.e3(MIR_OR, e.r(image[0]), e.r(image[0]), e.r(e.t0));
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U16, e.L->fopc, e.cpu));
            e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(48));
            e.e3(MIR_OR, e.r(image[0]), e.r(image[0]), e.r(e.t0));
            for (u32 n = 0; n < 8; ++n) {
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->ftag + n, e.cpu));
                e.e3(MIR_NE, e.r(e.t0), e.r(e.t0), e.i(X87::TAG_empty));
                e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(32 + n));
                e.e3(MIR_OR, e.r(image[0]), e.r(image[0]), e.r(e.t0));
                const auto p = fx_physical(e, top, n), lo = image[4 + n * 2], hi = image[5 + n * 2];
                const auto raw = e.lab(), converted = e.lab();
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu));
                e.e3(MIR_URSH, e.r(e.t0), e.r(e.t0), e.r(p));
                e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1));
                e.br(MIR_BNE, raw, e.r(e.t0), e.i(0));
                if (e.nb->snap_x87mode == 2) {
                    const auto wide = e.lab();
                    if (e.st->x87precision == X87::core::NATIVE_FP32) {
                        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
                        e.e3(MIR_URSH, e.r(e.t0), e.r(e.t0), e.r(p));
                        e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1));
                        e.br(MIR_BNE, wide, e.r(e.t0), e.i(0));
                        fx_widen(e, p, lo, hi, true, rare); e.jmp(converted);
                    }
                    e.place(wide); fx_widen(e, p, lo, hi, false, rare);
                } else {
                    e.e3(MIR_MUL, e.r(e.t0), e.r(p), e.i(sizeof(floatx80)));
                    e.e2(MIR_MOV, e.r(lo), e.mi(MIR_T_U64, e.L->fst_raw + offsetof(floatx80, low), e.cpu, e.t0));
                    e.e2(MIR_MOV, e.r(hi), e.mi(MIR_T_U16, e.L->fst_raw + offsetof(floatx80, high), e.cpu, e.t0));
                }
                e.jmp(converted); e.place(raw);
                e.e3(MIR_LSH, e.r(e.t0), e.r(p), e.i(3));
                e.e2(MIR_MOV, e.r(lo), e.mi(MIR_T_U64, e.L->fmmx, e.cpu, e.t0));
                e.e2(MIR_MOV, e.r(hi), e.i(0xffff)); e.place(converted);
            }
            for (u32 n = 0; n < 2; ++n) {
                e.e2(MIR_MOV, e.r(image[1 + n]), e.m(MIR_T_U32, n ? e.L->fdata_off : e.L->fins_off, e.cpu));
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U16, n ? e.L->fdata_sel : e.L->fins_sel, e.cpu));
                e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(32));
                e.e3(MIR_OR, e.r(image[1 + n]), e.r(image[1 + n]), e.r(e.t0));
            }
            const auto no_sse = e.lab(); e.br(MIR_BEQ, no_sse, e.r(has_sse), e.i(0));
            if (e.st->sse_fast)
                e.call_direct_rv0(reinterpret_cast<const void *>(&h_mxcsr_take_host_status), e.t0);
            e.e2(MIR_MOV, e.r(image[3]), e.m(MIR_T_U32, e.L->mxcsr, e.cpu));
            e.e3(MIR_OR, e.r(image[3]), e.r(image[3]), e.i(u64{0xffbf} << 32));
            for (u32 n = 0; n < 16; ++n)
                e.e2(MIR_MOV, e.r(image[20 + n]), e.m(MIR_T_U64, e.L->xmm + n * 8, e.cpu));
            e.place(no_sse);
            for (u32 n = 0; n < 512; n += 8) {
                e.e3(MIR_ADDS, e.r(e.tea), e.r(address), e.i(n));
                mem_write_resolve(e, ea_seg(c), e.tea, 8);
            }
            for (u32 n = 0; n < 58; ++n) {
                e.e3(MIR_ADDS, e.r(e.tea), e.r(address), e.i(n * 8));
                mem_write(e, ea_seg(c), e.tea, 8, image[n], SK_CACHED);
            }
        } else {
            const auto cw = sse_reg(e, "fx_cw"), rc = sse_reg(e, "fx_rc"), ftw = sse_reg(e, "fx_ftw"),
                       rawmask = sse_reg(e, "fx_rawmask"), widemask = sse_reg(e, "fx_widemask");
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            const auto old_class = sse_reg(e, "fx_old_class");
            const u64 control_mask = C::NSM_FP_MASKED | (e.st->x87precision == X87::core::NATIVE_MIXED
                ? C::NSM_FP32 | C::NSM_FP64 : 0);
            e.e2(MIR_MOV, e.r(old_class), e.m(MIR_T_U64, e.L->nsm, e.cpu));
            e.e3(MIR_AND, e.r(old_class), e.r(old_class), e.i(control_mask));
#endif
            const auto no_validate = e.lab(); e.br(MIR_BEQ, no_validate, e.r(has_sse), e.i(0));
            e.e3(MIR_AND, e.r(e.t0), e.r(image[3]), e.i(0xffff0040u));
            e.br(MIR_BNE, rare, e.r(e.t0), e.i(0)); e.place(no_validate);
            e.e3(MIR_AND, e.r(cw), e.r(image[0]), e.i(0x1f3f));
            e.e3(MIR_OR, e.r(cw), e.r(cw), e.i(0x40));
            e.e3(MIR_URSH, e.r(rc), e.r(cw), e.i(10)); e.e3(MIR_AND, e.r(rc), e.r(rc), e.i(3));
            e.e3(MIR_URSH, e.r(top), e.r(image[0]), e.i(27)); e.e3(MIR_AND, e.r(top), e.r(top), e.i(7));
            e.e3(MIR_URSH, e.r(ftw), e.r(image[0]), e.i(32));
            e.e2(MIR_MOV, e.r(rawmask), e.i(0)); e.e2(MIR_MOV, e.r(widemask), e.i(0));
            std::array<MIR_reg_t, 8> bank{}, tags{}, physical{};
            for (u32 n = 0; n < 8; ++n) {
                const auto p = physical[n] = fx_physical(e, top, n), lo = image[4 + n * 2], hi = image[5 + n * 2];
                const auto value = bank[n] = sse_reg(e, "fx_bank", n), tag = tags[n] = sse_reg(e, "fx_tag", n),
                           exp = sse_reg(e, "fx_exp", n), sign = sse_reg(e, "fx_sign", n);
                const auto tagged = e.lab(), tag_special = e.lab(), tag_zero = e.lab(), raw = e.lab(),
                           zero = e.lab(), converted = e.lab();
                e.e2(MIR_UEXT16, e.r(hi), e.r(hi));
                e.e3(MIR_AND, e.r(exp), e.r(hi), e.i(0x7fff));
                e.e2(MIR_MOV, e.r(tag), e.i(X87::TAG_empty));
                e.e3(MIR_URSH, e.r(e.t0), e.r(ftw), e.r(p)); e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1));
                e.br(MIR_BEQ, tagged, e.r(e.t0), e.i(0));
                e.br(MIR_BEQ, tag_zero, e.r(exp), e.i(0));
                e.br(MIR_BEQ, tag_special, e.r(exp), e.i(0x7fff));
                e.br(MIR_BGE, tag_special, e.r(lo), e.i(0));
                e.e2(MIR_MOV, e.r(tag), e.i(X87::TAG_valid)); e.jmp(tagged);
                e.place(tag_zero); e.br(MIR_BNE, tag_special, e.r(lo), e.i(0));
                e.e2(MIR_MOV, e.r(tag), e.i(X87::TAG_zero)); e.jmp(tagged);
                e.place(tag_special); e.e2(MIR_MOV, e.r(tag), e.i(X87::TAG_special)); e.place(tagged);
                e.e2(MIR_MOV, e.r(value), e.r(lo));
                e.br(MIR_BEQ, raw, e.r(hi), e.i(0xffff));
                if (e.nb->snap_x87mode == 2) {
                    e.e3(MIR_URSH, e.r(sign), e.r(hi), e.i(15));
                    e.br(MIR_BEQ, zero, e.r(exp), e.i(0));
                    e.br(MIR_BGE, rare, e.r(lo), e.i(0));
                    e.br(MIR_UBLT, rare, e.r(exp), e.i(16383 - 1022));
                    e.br(MIR_UBGT, rare, e.r(exp), e.i(16383 + 1023));
                    // Apple Silicon: host long double is binary64.
                    if constexpr (sizeof(long double) == sizeof(f64)) {
                        e.e2(MIR_MOV, e.r(e.oa), e.i(0)); fx_round(e, value, e.oa, rc, 11);
                    } else fx_round(e, value, sign, rc, 11);
                    e.e3(MIR_URSH, e.r(e.t0), e.r(value), e.i(53));
                    e.e3(MIR_URSH, e.r(value), e.r(value), e.r(e.t0));
                    e.e3(MIR_ADD, e.r(exp), e.r(exp), e.r(e.t0));
                    e.br(MIR_UBGT, rare, e.r(exp), e.i(16383 + 1023));
                    e.e3(MIR_ADD, e.r(exp), e.r(exp), e.i(1023 - 16383));
                    if (e.st->x87precision == X87::core::NATIVE_FP32) {
                        e.br(MIR_UBLT, rare, e.r(exp), e.i(1023 - 126));
                        e.br(MIR_UBGT, rare, e.r(exp), e.i(1023 + 127));
                        fx_round(e, value, sign, rc, 29);
                        e.e3(MIR_URSH, e.r(e.t0), e.r(value), e.i(24));
                        e.e3(MIR_URSH, e.r(value), e.r(value), e.r(e.t0));
                        e.e3(MIR_ADD, e.r(exp), e.r(exp), e.r(e.t0));
                        e.br(MIR_UBGT, rare, e.r(exp), e.i(1023 + 127));
                        e.e3(MIR_ADD, e.r(exp), e.r(exp), e.i(127 - 1023));
                        e.e3(MIR_AND, e.r(value), e.r(value), e.i(0x7fffff));
                        e.e3(MIR_LSH, e.r(exp), e.r(exp), e.i(23));
                    } else {
                        if (e.st->x87precision == X87::core::NATIVE_MIXED) {
                            const auto wide = e.lab(), width_done = e.lab();
                            e.br(MIR_UBLT, wide, e.r(exp), e.i(1023 - 126));
                            e.br(MIR_UBGT, wide, e.r(exp), e.i(1023 + 127));
                            e.e3(MIR_AND, e.r(e.t0), e.r(value), e.i((u64{1} << 29) - 1));
                            e.br(MIR_BEQ, width_done, e.r(e.t0), e.i(0)); e.place(wide);
                            e.e3(MIR_LSH, e.r(e.t0), e.i(1), e.r(p));
                            e.e3(MIR_OR, e.r(widemask), e.r(widemask), e.r(e.t0)); e.place(width_done);
                        }
                        e.e3(MIR_AND, e.r(value), e.r(value), e.i((u64{1} << 52) - 1));
                        e.e3(MIR_LSH, e.r(exp), e.r(exp), e.i(52));
                    }
                    e.e3(MIR_OR, e.r(value), e.r(value), e.r(exp));
                    const auto signed_value = e.lab(); e.jmp(signed_value);
                    e.place(zero); e.br(MIR_BNE, rare, e.r(lo), e.i(0));
                    e.e2(MIR_MOV, e.r(value), e.i(0)); e.place(signed_value);
                    e.e3(MIR_LSH, e.r(e.t0), e.r(sign), e.i(e.st->x87precision == X87::core::NATIVE_FP32 ? 31 : 63));
                    e.e3(MIR_OR, e.r(value), e.r(value), e.r(e.t0));
                }
                e.jmp(converted); e.place(raw);
                e.e3(MIR_LSH, e.r(e.t0), e.i(1), e.r(p));
                e.e3(MIR_OR, e.r(rawmask), e.r(rawmask), e.r(e.t0)); e.place(converted);
            }
            e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fcw, e.cpu), e.r(cw));
            e.e3(MIR_URSH, e.r(e.t0), e.r(image[0]), e.i(16));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(0xc7ff));
            e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fsw, e.cpu), e.r(e.t0));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->ftop, e.cpu), e.r(top));
            e.e3(MIR_URSH, e.r(e.t0), e.r(image[0]), e.i(48));
            e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fopc, e.cpu), e.r(e.t0));
            for (u32 n = 0; n < 2; ++n) {
                e.e2(MIR_MOV, e.m(MIR_T_U32, n ? e.L->fdata_off : e.L->fins_off, e.cpu), e.r(image[1 + n]));
                e.e3(MIR_URSH, e.r(e.t0), e.r(image[1 + n]), e.i(32));
                e.e2(MIR_MOV, e.m(MIR_T_U16, n ? e.L->fdata_sel : e.L->fins_sel, e.cpu), e.r(e.t0));
            }
            for (u32 n = 0; n < 8; ++n) {
                const auto p = physical[n];
                const auto normal = e.lab(), committed = e.lab();
                e.e2(MIR_MOV, e.mi(MIR_T_U8, e.L->ftag, e.cpu, p), e.r(tags[n]));
                e.e3(MIR_URSH, e.r(e.t0), e.r(rawmask), e.r(p)); e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1));
                e.br(MIR_BEQ, normal, e.r(e.t0), e.i(0));
                e.e3(MIR_LSH, e.r(e.t0), e.r(p), e.i(3));
                e.e2(MIR_MOV, e.mi(MIR_T_U64, e.L->fmmx, e.cpu, e.t0), e.r(bank[n])); e.jmp(committed);
                e.place(normal);
                if (e.nb->snap_x87mode == 2) {
                    const bool fp32 = e.st->x87precision == X87::core::NATIVE_FP32;
                    e.e3(MIR_LSH, e.r(e.t0), e.r(p), e.i(fp32 ? 2 : 3));
                    e.e2(MIR_MOV, e.mi(fp32 ? MIR_T_U32 : MIR_T_U64, fp32 ? e.L->fst_f : e.L->fst_d, e.cpu, e.t0), e.r(bank[n]));
                } else {
                    e.e3(MIR_MUL, e.r(e.t0), e.r(p), e.i(sizeof(floatx80)));
                    e.e2(MIR_MOV, e.mi(MIR_T_U64, e.L->fst_raw + offsetof(floatx80, low), e.cpu, e.t0), e.r(image[4 + n * 2]));
                    e.e2(MIR_MOV, e.mi(MIR_T_U16, e.L->fst_raw + offsetof(floatx80, high), e.cpu, e.t0), e.r(image[5 + n * 2]));
                }
                e.place(committed);
            }
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fmmx_raw_mask, e.cpu), e.r(rawmask));
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fwide, e.cpu), e.r(widemask));
            const auto no_sse = e.lab(); e.br(MIR_BEQ, no_sse, e.r(has_sse), e.i(0));
            e.e2(MIR_MOV, e.m(MIR_T_U32, e.L->mxcsr, e.cpu), e.r(image[3]));
            if (e.st->sse_fast)
                e.call_direct_rv0(reinterpret_cast<const void *>(&h_mxcsr_drop_host_status), e.t0);
            for (u32 n = 0; n < 16; ++n) e.e2(MIR_MOV, e.m(MIR_T_U64, e.L->xmm + n * 8, e.cpu), e.r(image[20 + n]));
            e.place(no_sse);
            e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fhost_control_pending, e.cpu), e.i(e.nb->snap_x87mode >= 1));
            fx_restore_mask(e, cw, widemask);
            e.x87_host_control_clean = false; e.x87_wide_compile_unknown = true; e.sse_forget();
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            const auto same_class = e.lab();
            e.e3(MIR_AND, e.r(e.t0), e.r(e.gmask), e.i(control_mask));
            e.br(MIR_BEQ, same_class, e.r(old_class), e.r(e.t0));
            emit_fldcw_conditional_boundary(e); e.place(same_class);
#else
            e.x87_cw_dirty = true;
#endif
        }
        e.jmp(done); e.place(rare); emit_indexed_ci_bail(e, e.nb, e.k); e.place(done);
    }
