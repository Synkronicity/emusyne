        void region_x87_load() {
            x87_meta_acquire();
            e2(MIR_MOV, r(region_x87_wide), m(MIR_T_U8, L->fwide, cpu));
            e3(MIR_LSH, r(xmeta_tmp), r(region_x87_wide), i(8));
            e3(MIR_OR, r(region_x87_wide), r(region_x87_wide), r(xmeta_tmp));
            e3(MIR_URSH, r(region_x87_wide), r(region_x87_wide), r(vtop));
            e3(MIR_AND, r(region_x87_wide), r(region_x87_wide), i(255));
            for (u32 n = 0; n < 8; ++n) {
                if (!(region_x87_slots & (1u << n))) continue;
                e3(MIR_ADD, r(t4), r(vtop), i(n));
                e3(MIR_AND, r(t4), r(t4), i(7));
                e3(MIR_LSH, r(t4), r(t4), i(x87_float_bank ? 2 : 3));
                e2(x87_float_bank ? MIR_FMOV : MIR_DMOV, r(region_x87_payload[n]),
                   mi(x87_float_bank ? MIR_T_F : MIR_T_D,
                      x87_float_bank ? L->fst_f : L->fst_d, cpu, t4));
                if (region_x87_dual) {
                    e3(MIR_LSH, r(t4), r(t4), i(1));
                    e2(MIR_DMOV, r(region_x87_side[n]), mi(MIR_T_D, L->fst_d, cpu, t4));
                }
            }
        }

        void x87_reset_notes() {
            x87_last_opc = x87_fault_opc = 0;
            x87_last_seg = x87_data_seg = -1;
            x87_data_valid = false;
        }

        void region_x87_model() {
            for (u32 n = 0; n < 8; ++n)
                xs[n] = {XS_UNKNOWN, 0, false, xbase[n]};
            xu = 0;
            x87_res_count = 0;
            vtop_valid = xmeta_valid = xmeta_dirty = true;
        }

        bool region_x87_plain_merge() const {
            return st->x87precision != X87::core::NATIVE_MIXED && x87_double != x87_float_bank;
        }

        bool region_x87_merges(u32 n) const {
            return (xs[n].res == XS_RES || xs[n].res == XS_GHOST) && x87_value_needs_store(n);
        }

        u8 region_x87_wide_clear() const {
            u8 mask = 0;
            for (u32 n = 0; n < 8; ++n) {
                if (xs[n].res == XS_GHOST || xs[n].res == XS_EMPTY) mask |= static_cast<u8>(1u << n);
                if (region_x87_dual && xs[n].res == XS_RES && x87_value_needs_store(n))
                    mask |= static_cast<u8>(1u << n);
            }
            return mask;
        }

        void region_x87_merge() {
            for (u32 n = 0; n < 8; ++n) {
                if (xs[n].res == XS_GHOST || xs[n].res == XS_EMPTY)
                    e3(MIR_AND, r(region_x87_wide), r(region_x87_wide), i(255 ^ (1u << n)));
                if ((xs[n].res != XS_RES && xs[n].res != XS_GHOST) ||
                    !x87_value_needs_store(n)) continue;
                const auto op = x87_double
                    ? (x87_float_bank ? MIR_D2F : MIR_DMOV)
                    : (x87_float_bank ? MIR_FMOV : MIR_F2D);
                e2(op, r(region_x87_payload[n]), r(xs[n].v));
                if (region_x87_dual && xs[n].res == XS_RES)
                    e3(MIR_AND, r(region_x87_wide), r(region_x87_wide), i(255 ^ (1u << n)));
                if (st->x87precision == X87::core::NATIVE_MIXED && xs[n].res == XS_RES) {
                    e2(MIR_D2F, r(f32tmp), r(region_x87_payload[n]));
                    e2(MIR_F2D, r(f64tmp), r(f32tmp));
                    e2(MIR_D2IB, r(t2), r(region_x87_payload[n]));
                    e2(MIR_D2IB, r(t3), r(f64tmp));
                    e3(MIR_NE, r(t2), r(t2), r(t3));
                    e3(MIR_LSH, r(t2), r(t2), i(n));
                    e3(MIR_AND, r(region_x87_wide), r(region_x87_wide), i(255 ^ (1u << n)));
                    e3(MIR_OR, r(region_x87_wide), r(region_x87_wide), r(t2));
                }
            }
        }

        // Nearly every instruction ends with C1 = 0.
        void x87_defer_c1_clear() {
            x87_c1_pending = true;
            if (!x87_inline) x87_publish_c1_clear();
        }

        void x87_publish_c1_clear() {
            if (!x87_c1_pending) return;
            put(MIR_new_insn(mc, MIR_MOV, r(xmeta_tmp), m(MIR_T_U16, L->fsw, cpu)));
            e3(MIR_AND, r(xmeta_tmp), r(xmeta_tmp), i(~static_cast<i64>(X87::SW_C1)));
            e2(MIR_MOV, m(MIR_T_U16, L->fsw, cpu), r(xmeta_tmp));
            if (!x87_inline) x87_c1_pending = false;
        }

        void region_x87_edge() {
            x87_publish_c1_clear();
            x87_c1_pending = false;
            x87_publish_notes();
            region_x87_merge();
            const u32 shift = static_cast<u32>(-xu) & 7;
            if (shift) {
                const auto mov = x87_float_bank ? MIR_FMOV : MIR_DMOV;
                u8 visited = 0;
                for (u32 start = 0; start < 8; ++start) {
                    if (visited & (1u << start)) continue;
                    e2(mov, r(region_x87_tmp), r(region_x87_payload[start]));
                    if (region_x87_dual)
                        e2(MIR_DMOV, r(region_x87_side_tmp), r(region_x87_side[start]));
                    u32 dst = start;
                    for (;;) {
                        visited |= 1u << dst;
                        const u32 src = (dst + shift) & 7;
                        e2(mov, r(region_x87_payload[dst]),
                           r(src == start ? region_x87_tmp : region_x87_payload[src]));
                        if (region_x87_dual)
                            e2(MIR_DMOV, r(region_x87_side[dst]),
                               r(src == start ? region_x87_side_tmp : region_x87_side[src]));
                        if (src == start) break;
                        dst = src;
                    }
                }
                e3(MIR_URSH, r(xmeta_tmp), r(xtags), i(shift * 8));
                e3(MIR_LSH, r(xtags), r(xtags), i(64 - shift * 8));
                e3(MIR_OR, r(xtags), r(xtags), r(xmeta_tmp));
                e3(MIR_URSH, r(xmeta_tmp), r(xraw), i(shift));
                e3(MIR_LSH, r(xraw), r(xraw), i(8 - shift));
                e3(MIR_OR, r(xraw), r(xraw), r(xmeta_tmp));
                e3(MIR_AND, r(xraw), r(xraw), i(255));
                e3(MIR_URSH, r(xmeta_tmp), r(region_x87_wide), i(shift));
                e3(MIR_LSH, r(region_x87_wide), r(region_x87_wide), i(8 - shift));
                e3(MIR_OR, r(region_x87_wide), r(region_x87_wide), r(xmeta_tmp));
                e3(MIR_AND, r(region_x87_wide), r(region_x87_wide), i(255));
                e3(MIR_ADD, r(vtop), r(vtop), i(shift));
                e3(MIR_AND, r(vtop), r(vtop), i(7));
            }
            region_x87_model();
            x87_reset_notes();
        }

        void region_x87_publish() {
            region_x87_merge();
            if (region_x87_publisher) {
                commit_deferred_nzcv(NZR_CALL);
                for (u32 n = 0; n < std::size(region_x87_call_gpr); ++n)
                    if (region_x87_call_gpr[n])
                        e2(MIR_MOV, r(region_x87_call_gpr[n]), r(greg[n]));
                MIR_op_t args[25] = {
                    MIR_new_ref_op(mc, region_x87_publish_proto),
                    MIR_new_ref_op(mc, region_x87_publisher), r(gmask),
                    r(cpu), r(vtop), r(xtags), r(xraw), r(region_x87_wide), i(-xu)};
                for (u32 n = 0; n < 8; ++n) {
                    args[9 + n] = r(region_x87_payload[n]);
                    args[17 + n] = r(region_x87_side[n]);
                }
                put(MIR_new_insn_arr(mc, MIR_CALL, std::size(args), args));
                for (u32 n = 0; n < std::size(region_x87_call_gpr); ++n)
                    if (region_x87_call_gpr[n])
                        e2(MIR_MOV, r(greg[n]), r(region_x87_call_gpr[n]));
                return;
            }
            x87_meta_spill(true);
            region_x87_publish_stores(i(-xu));
        }

        void region_x87_publish_stores(MIR_op_t top_delta) {
            for (u32 n = 0; n < 8; ++n) {
                if (!(region_x87_slots & (1u << n))) continue;
                e3(MIR_ADD, r(t4), r(vtop), i(n));
                e3(MIR_AND, r(t4), r(t4), i(7));
                e3(MIR_LSH, r(t4), r(t4), i(x87_float_bank ? 2 : 3));
                e2(x87_float_bank ? MIR_FMOV : MIR_DMOV,
                   mi(x87_float_bank ? MIR_T_F : MIR_T_D,
                      x87_float_bank ? L->fst_f : L->fst_d, cpu, t4),
                   r(region_x87_payload[n]));
                if (region_x87_dual) {
                    e3(MIR_LSH, r(t4), r(t4), i(1));
                    e2(MIR_DMOV, mi(MIR_T_D, L->fst_d, cpu, t4), r(region_x87_side[n]));
                }
            }
            e3(MIR_ADD, r(t4), r(vtop), top_delta);
            e3(MIR_AND, r(t4), r(t4), i(7));
            e2(MIR_MOV, m(MIR_T_U8, L->ftop, cpu), r(t4));
            e3(MIR_LSH, r(t2), r(region_x87_wide), r(vtop));
            e3(MIR_SUB, r(t3), i(8), r(vtop));
            e3(MIR_URSH, r(t3), r(region_x87_wide), r(t3));
            e3(MIR_OR, r(t2), r(t2), r(t3));
            e2(MIR_MOV, m(MIR_T_U8, L->fwide, cpu), r(t2));
            if (st->x87precision == X87::core::NATIVE_MIXED || region_x87_dual) {
                e2(MIR_MOV, r(t4), m(MIR_T_I64, L->nsm, cpu));
                e3(MIR_AND, r(t4), r(t4), i(~static_cast<i64>(C::NSM_X87_NARROW | C::NSM_X87_WIDE)));
                MIR_label_t narrow = lab(), done = lab();
                br(MIR_BEQ, narrow, r(region_x87_wide), i(0));
                e3(MIR_OR, r(t4), r(t4), i(C::NSM_X87_NARROW));
                jmp(done);
                place(narrow);
                e3(MIR_OR, r(t4), r(t4), i(C::NSM_X87_WIDE));
                place(done);
                e2(MIR_MOV, m(MIR_T_I64, L->nsm, cpu), r(t4));
                e2(MIR_MOV, r(gmask), r(t4));
            }
        }

        void x87_meta_acquire() {
            if (xmeta_valid) return;
            const auto top = need_vtop();
            e3(MIR_LSH, r(xmeta_shift), r(top), i(3));
            e3(MIR_SUB, r(xmeta_other), i(0), r(xmeta_shift));
            e3(MIR_AND, r(xmeta_other), r(xmeta_other), i(63));
            e2(MIR_MOV, r(xtags), m(MIR_T_U64, L->ftag, cpu));
            e3(MIR_LSH, r(xmeta_tmp), r(xtags), r(xmeta_other));
            e3(MIR_URSH, r(xtags), r(xtags), r(xmeta_shift));
            e3(MIR_OR, r(xtags), r(xtags), r(xmeta_tmp));
            e2(MIR_MOV, r(xraw), m(MIR_T_U8, L->fmmx_raw_mask, cpu));
            e3(MIR_LSH, r(xmeta_tmp), r(xraw), i(8));
            e3(MIR_OR, r(xraw), r(xraw), r(xmeta_tmp));
            e3(MIR_URSH, r(xraw), r(xraw), r(top));
            e3(MIR_AND, r(xraw), r(xraw), i(255));
            xmeta_valid = true;
        }

        void x87_tag_read(u32 k, MIR_reg_t dst) {
            e3(MIR_URSH, r(dst), r(xtags), i(k * 8));
            e3(MIR_AND, r(dst), r(dst), i(255));
        }

        void x87_tag_write(u32 k, MIR_op_t value, bool clear_raw = false) {
            e3(MIR_LSH, r(xmeta_tmp), value, i(k * 8));
            e3(MIR_AND, r(xtags), r(xtags), i(static_cast<i64>(~(0xFFull << (k * 8)))));
            e3(MIR_OR, r(xtags), r(xtags), r(xmeta_tmp));
            if (clear_raw) e3(MIR_AND, r(xraw), r(xraw), i(255 ^ (1u << k)));
            xmeta_dirty = true;
        }

        void x87_meta_spill(bool keep) {
            if (xmeta_valid && xmeta_dirty) {
                const auto top = need_vtop();
                e3(MIR_LSH, r(xmeta_shift), r(top), i(3));
                e3(MIR_SUB, r(xmeta_other), i(0), r(xmeta_shift));
                e3(MIR_AND, r(xmeta_other), r(xmeta_other), i(63));
                e3(MIR_URSH, r(xmeta_tmp), r(xtags), r(xmeta_other));
                e3(MIR_LSH, r(xmeta_shift), r(xtags), r(xmeta_shift));
                e3(MIR_OR, r(xmeta_tmp), r(xmeta_tmp), r(xmeta_shift));
                e2(MIR_MOV, m(MIR_T_U64, L->ftag, cpu), r(xmeta_tmp));
                e3(MIR_LSH, r(xmeta_tmp), r(xraw), r(top));
                e3(MIR_SUB, r(xmeta_other), i(8), r(top));
                e3(MIR_URSH, r(xmeta_shift), r(xraw), r(xmeta_other));
                e3(MIR_OR, r(xmeta_tmp), r(xmeta_tmp), r(xmeta_shift));
                e2(MIR_MOV, m(MIR_T_U8, L->fmmx_raw_mask, cpu), r(xmeta_tmp));
            }
            if (!keep) xmeta_valid = xmeta_dirty = false;
        }

        bool x87_value_needs_store(u32 k) const {
            return xs[k].dirty || (x87_double == x87_float_bank);
        }
        bool stage_adj_pending{};
        bool x87_cw_dirty{};
        u8 x87_wide_compile_mask{};
        bool x87_wide_compile_unknown{};
        bool x87_host_control_clean{};
#ifdef PC_CI_NATIVE_CCALL_PROFILE
        u8 x87_fast_fallback_reason{};
#endif
        void x87_exit_top_fix() {
            if (!x87_inline || !xu) return;
            e2(MIR_MOV, r(t5), m(MIR_T_U8, L->ftop, cpu));
            e3(MIR_ADD, r(t5), r(t5), i(-xu));
            e3(MIR_AND, r(t5), r(t5), i(7));
            e2(MIR_MOV, m(MIR_T_U8, L->ftop, cpu), r(t5));
        }

        void clear_staged_adj(bool force = false,
                              MIR_reg_t scratch = MIR_NON_VAR) {
            if (!stage_adj_pending && !force) return;
            if (scratch == MIR_NON_VAR) scratch = t5;
            e2(MIR_MOV, r(scratch), i(0));
            e2(MIR_MOV, m(MIR_T_I8, L->ftop_adj, cpu), r(scratch));
            stage_adj_pending = false;
        }

        void finish_fault_helper() {
            clear_staged_adj();
            if (rep_cycle_live) {
                e2(MIR_MOV, r(t5), i(0));
                e2(MIR_MOV, m(MIR_T_I32, L->settle_dynamic, cpu), r(t5));
            }
        }

        void finish_raw_access() {
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
            clear_staged_adj();
#else
            finish_fault_helper();
#endif
        }

        u32 kof(i32 sti) const { return static_cast<u32>(sti - xu) & 7; }

        MIR_reg_t need_vtop() {
            if (!vtop_valid) {
                e2(MIR_MOV, r(vtop), m(MIR_T_U8, L->ftop, cpu));
                vtop_valid = true;
            }
            return vtop;
        }

        void xslot_reg(u32 k, MIR_reg_t dst) {
            e3(MIR_ADD, r(dst), r(need_vtop()), i(k));
            e3(MIR_AND, r(dst), r(dst), i(7));
        }

        void x87_swap_mmx_payload(u32 a, u32 b) {
            if (a == b) return;
            xslot_reg(a, t3);
            xslot_reg(b, t4);
            e3(MIR_LSH, r(t3), r(t3), i(3));
            e3(MIR_LSH, r(t4), r(t4), i(3));
            e2(MIR_MOV, r(t0), mi(MIR_T_U64, L->fmmx, cpu, t3));
            e2(MIR_MOV, r(t2), mi(MIR_T_U64, L->fmmx, cpu, t4));
            e2(MIR_MOV, mi(MIR_T_U64, L->fmmx, cpu, t3), r(t2));
            e2(MIR_MOV, mi(MIR_T_U64, L->fmmx, cpu, t4), r(t0));
        }
        const void *x87_spill_fn{};
        MIR_reg_t xlea{};
        MIR_reg_t xprev_opc{}, xprev_io{}, xprev_is{}, xprev_do{}, xprev_ds{};
        MIR_reg_t fvt{}, fvu{}, f32tmp{}, f64tmp{}, f64cmp{};
        MIR_reg_t f64res{};
        MIR_type_t xtype() const { return x87_double ? MIR_T_D : MIR_T_F; }
        MIR_insn_code_t xmov() const { return x87_double ? MIR_DMOV : MIR_FMOV; }
        MIR_insn_code_t xadd() const { return x87_double ? MIR_DADD : MIR_FADD; }
        MIR_insn_code_t xsub() const { return x87_double ? MIR_DSUB : MIR_FSUB; }
        MIR_insn_code_t xmul() const { return x87_double ? MIR_DMUL : MIR_FMUL; }
        MIR_insn_code_t xdiv() const { return x87_double ? MIR_DDIV : MIR_FDIV; }
        MIR_insn_code_t xsqrt() const { return x87_double ? MIR_DSQRT : MIR_FSQRT; }
        MIR_insn_code_t xeq() const { return x87_double ? MIR_DEQ : MIR_FEQ; }
        MIR_insn_code_t xlt() const { return x87_double ? MIR_DLT : MIR_FLT; }
        // The 11-bit FOP 0 is real: FADD m32 [eAX], D8 00.
        static constexpr u16 X87_NOTE_PRESENT = 0x8000;
        u16 x87_last_opc{};
        u32 x87_last_eip{};
        i32 x87_last_seg{-1}; // Register-form x87 instructions update FIP/FOP but retain the data pointer
                                 // of the most recent memory-form instruction.
        bool x87_data_valid{};
        i32 x87_data_seg{-1};
        u16 x87_fault_opc{};
        u32 x87_fault_eip{};
        i32 x87_fault_seg{-1};
        MIR_reg_t x87_fault_ea{};
        enum : u8 { XS_UNKNOWN = 0, XS_EMPTY, XS_RES, XS_GHOST, XS_PIN };
        // The slot was popped: architecturally its DATA remains; FSAVE stores the bytes of
        // empty-tagged slots.
        MIR_reg_t xpin[8]{};
        MIR_reg_t xbase[8]{};


        u32 x87_pin_map() const {
            u32 packed = 0;
            for (u32 j = 0; j < 8; j++)
                packed |= static_cast<u32>(xs[kof(static_cast<i32>(j))].pin) << (3 * j);
            return packed;
        }

        // MMX register names are fixed physical slots, independent of x87 TOP.
        void mmx_spill(bool keep) {
            for (u32 n = 0; n < 8; n++) {
                if (mmx[n].dirty)
                    e2(MIR_DMOV, m(MIR_T_D, L->fmmx + static_cast<i64>(n) * 8, cpu),
                       r(mmx[n].v));
                if (!keep) {
                    mmx[n].valid = false;
                    mmx[n].dirty = false;
                }
            }
        }

        void x87_pin_canonicalize(bool commit_model) {
            u8 src[8]{}, next_res[8]{};
            for (u32 j = 0; j < 8; j++) {
                const x87s &slot = xs[kof(static_cast<i32>(j))];
                src[j] = slot.pin;
                next_res[j] = slot.res;
            }
            bool seen[8]{};
            for (u32 start = 0; start < 8; start++) {
                if (seen[start] || src[start] == start) { seen[start] = true; continue; }
                e2(xmov(), r(fvt), r(xpin[start]));
                u32 cur = start;
                for (;;) {
                    seen[cur] = true;
                    const u32 from = src[cur];
                    if (from == start) {
                        e2(xmov(), r(xpin[cur]), r(fvt));
                        break;
                    }
                    e2(xmov(), r(xpin[cur]), r(xpin[from]));
                    cur = from;
                }
            }
            if (!commit_model) return;
            for (u32 j = 0; j < 8; j++) {
                xs[j].res = next_res[j];
                xs[j].pin = static_cast<u8>(j);
                xs[j].v = xpin[j];
            }
        }

        void x87_publish_notes() {
            const i32 note_data_seg = x87_last_seg >= 0
                ? x87_last_seg : (x87_data_valid ? x87_data_seg : -1);
            const MIR_reg_t note_data_ea = x87_last_seg >= 0 && x87_fault_opc
                ? x87_fault_ea : xlea;
            if (x87_last_opc && x87_note_mode == X87_NOTE_SHARED) {
                u64 packed = static_cast<u64>(x87_last_opc & 0x7FF) << 18;
                if (note_data_seg >= 0)
                    packed |= (1ull << 63) | (static_cast<u64>(note_data_seg) << 15);
                e3(MIR_ADD, r(t5), r(veip), i(x87_last_eip));
                call_rv3(reinterpret_cast<const void *>(&h_x87_note_inline), p_x3, t0,
                         i(static_cast<i64>(packed)), r(t5),
                         note_data_seg >= 0 ? r(note_data_ea) : i(0));
            } else if (x87_last_opc && x87_note_mode == X87_NOTE_SPECIALIZED &&
                       (snap & C::NSM_PROT_NOT_V86)) {
                req |= C::NSM_PROT_NOT_V86;

                // An x87 instruction does not change EFLAGS.
                e3(MIR_ADD, r(t4), r(veip), i(x87_last_eip));
                e2(MIR_UEXT32, r(t4), r(t4));
                e2(MIR_MOV, r(t5), m(MIR_T_U16, L->cs, cpu));
                e3(MIR_LSH, r(t5), r(t5), i(32));
                e3(MIR_OR, r(t5), r(t5), i(static_cast<i64>(
                    static_cast<u64>(x87_last_opc & 0x7FF) << 48)));
                e3(MIR_OR, r(t4), r(t4), r(t5));
                e2(MIR_MOV, m(MIR_T_I64, L->fins_off, cpu), r(t4));

                if (note_data_seg >= 0) {
                    e2(MIR_UEXT32, r(t4), r(note_data_ea));
                    e2(MIR_MOV, r(t5), m(MIR_T_U16, L->segsel[note_data_seg], cpu));
                    e3(MIR_LSH, r(t5), r(t5), i(32));
                    e3(MIR_OR, r(t4), r(t4), r(t5));
                    e2(MIR_MOV, m(MIR_T_I64, L->fdata_off, cpu), r(t4));
                }
            } else if (x87_last_opc && x87_note_mode == X87_NOTE_SPECIALIZED) {
                u64 packed = static_cast<u64>(x87_last_opc & 0x7FF) << 18;
                if (note_data_seg >= 0)
                    packed |= (1ull << 63) | (static_cast<u64>(note_data_seg) << 15);
                e3(MIR_ADD, r(t5), r(veip), i(x87_last_eip));
                call_rv3(reinterpret_cast<const void *>(&h_x87_note_inline), p_x3, t0,
                         i(static_cast<i64>(packed)), r(t5),
                         note_data_seg >= 0 ? r(note_data_ea) : i(0));
            } else if (x87_last_opc && x87_note_mode == X87_NOTE_DIRECT) {
                e2(MIR_MOV, r(t5), i(x87_last_opc & 0x7FF));
                e2(MIR_MOV, m(MIR_T_U16, L->fopc, cpu), r(t5));
                e2(MIR_MOV, r(t5), m(MIR_T_U16, L->cs, cpu));
                e2(MIR_MOV, m(MIR_T_U16, L->fins_sel, cpu), r(t5));
                // Real/V86 stores linear, base-added offsets.
                MIR_label_t Lreal = lab(), Lptr_done = lab();
                e2(MIR_MOV, r(t0), m(MIR_T_U32, L->cr0, cpu));
                e3(MIR_AND, r(t0), r(t0), i(1));
                br(MIR_BEQ, Lreal, r(t0), i(0));
                e2(MIR_MOV, r(t0), m(MIR_T_U8, L->f_vm, cpu));
                br(MIR_BNE, Lreal, r(t0), i(0));
                e3(MIR_ADD, r(t5), r(veip), i(x87_last_eip)); // protected: plain offsets
                e2(MIR_MOV, m(MIR_T_I32, L->fins_off, cpu), r(t5));
                if (note_data_seg >= 0) e2(MIR_MOV, r(t4), r(note_data_ea));
                jmp(Lptr_done);
                place(Lreal); // linear form: segment base added
                e3(MIR_ADD, r(t5), r(veip), i(x87_last_eip));
                e2(MIR_MOV, r(t0), m(MIR_T_U32, sgd(SEG_CS, L->sg_base), cpu));
                e3(MIR_ADD, r(t5), r(t5), r(t0));
                e2(MIR_MOV, m(MIR_T_I32, L->fins_off, cpu), r(t5));
                if (note_data_seg >= 0) {
                    e2(MIR_MOV, r(t0),
                       m(MIR_T_U32, sgd(static_cast<u32>(note_data_seg), L->sg_base), cpu));
                    e3(MIR_ADD, r(t4), r(note_data_ea), r(t0));
                }
                place(Lptr_done);
                if (note_data_seg >= 0) {
                    e2(MIR_MOV, m(MIR_T_I32, L->fdata_off, cpu), r(t4));
                    e2(MIR_MOV, r(t5), m(MIR_T_U16, L->segsel[note_data_seg], cpu));
                    e2(MIR_MOV, m(MIR_T_U16, L->fdata_sel, cpu), r(t5));
                }
            }
        }

        void x87_spill(bool keep, bool direct_top = false) {
            if (!x87_inline) return;
            x87_publish_c1_clear();
            if (!keep) x87_c1_pending = false;
            if (region_x87) {
                region_x87_publish();
                x87_publish_notes();
                return;
            }
            x87_meta_spill(keep);
            bool have_top = false;
            const auto fresh_top = [&] {
                if (!have_top) {
                    e2(MIR_MOV, r(t2), m(MIR_T_U8, L->ftop, cpu));
                    have_top = true;
                }
            };
            const bool mixed = st->x87precision == X87::core::NATIVE_MIXED;
            u8 wide_written = 0;
            bool wide_bits = false;
            for (u32 k = 0; k < 8; k++) {
                if (xs[k].res != XS_RES && xs[k].res != XS_GHOST
                ) continue;
                if (mixed && xs[k].res == XS_GHOST) wide_written |= static_cast<u8>(1u << k);
                if (x87_value_needs_store(k)) {
                fresh_top();
                e3(MIR_ADD, r(t4), r(t2), i(k));
                e3(MIR_AND, r(t4), r(t4), i(7));
                e3(MIR_LSH, r(t4), r(t4), i(x87_float_bank ? 2 : 3));
                if (x87_double && x87_float_bank) {
                    e2(MIR_D2F, r(f32tmp), r(xs[k].v));
                    e2(MIR_FMOV, mi(MIR_T_F, L->fst_f, cpu, t4), r(f32tmp));
                } else if (x87_double) {
                    e2(MIR_DMOV, mi(MIR_T_D, L->fst_d, cpu, t4), r(xs[k].v));
                    if (mixed && xs[k].res == XS_RES) {
                        e2(MIR_D2F, r(f32tmp), r(xs[k].v));
                        e2(MIR_F2D, r(f64tmp), r(f32tmp));
                        e2(MIR_D2IB, r(t4), r(xs[k].v));
                        e2(MIR_D2IB, r(t5), r(f64tmp));
                        e3(MIR_NE, r(t4), r(t4), r(t5));
                        if (k) e3(MIR_LSH, r(t4), r(t4), i(k));
                        if (wide_bits) e3(MIR_OR, r(xmeta_other), r(xmeta_other), r(t4));
                        else e2(MIR_MOV, r(xmeta_other), r(t4));
                        wide_bits = true;
                    }
                } else if (x87_float_bank) {
                    e2(MIR_FMOV, mi(MIR_T_F, L->fst_f, cpu, t4), r(xs[k].v));
                } else {
                    e2(MIR_F2D, r(f64tmp), r(xs[k].v));
                    e2(MIR_DMOV, mi(MIR_T_D, L->fst_d, cpu, t4), r(f64tmp));
                }
                if (mixed && xs[k].res == XS_RES) wide_written |= static_cast<u8>(1u << k);
                }
                if (!keep) {
                    const bool counted = xs[k].res == XS_RES || xs[k].res == XS_GHOST;
                    xs[k].res = xs[k].res == XS_GHOST ? XS_EMPTY : XS_UNKNOWN;
                    if (counted) x87_res_count--;
                }
            }
            if (wide_written) {
                fresh_top();
                e2(MIR_MOV, r(t4), i((0xffu ^ wide_written) * 0x101u));
                e3(MIR_LSH, r(t4), r(t4), r(t2));
                e3(MIR_URSH, r(t4), r(t4), i(8));
                e2(MIR_MOV, r(t5), m(MIR_T_U8, L->fwide, cpu));
                e3(MIR_AND, r(t5), r(t5), r(t4));
                if (wide_bits) {
                    e3(MIR_LSH, r(t4), r(xmeta_other), i(8));
                    e3(MIR_OR, r(t4), r(t4), r(xmeta_other));
                    e3(MIR_LSH, r(t4), r(t4), r(t2));
                    e3(MIR_URSH, r(t4), r(t4), i(8));
                    e3(MIR_OR, r(t5), r(t5), r(t4));
                }
                e3(MIR_AND, r(t5), r(t5), i(0xff));
                e2(MIR_MOV, m(MIR_T_U8, L->fwide, cpu), r(t5));
                static_assert(C::NSM_X87_WIDE == C::NSM_X87_NARROW << 1);
                e3(MIR_EQ, r(t5), r(t5), i(0));
                e2(MIR_MOV, r(t4), i(static_cast<i64>(C::NSM_X87_NARROW)));
                e3(MIR_LSH, r(t4), r(t4), r(t5));
                e2(MIR_MOV, r(t5), m(MIR_T_I64, L->nsm, cpu));
                e3(MIR_AND, r(t5), r(t5), i(~static_cast<i64>(C::NSM_X87_NARROW | C::NSM_X87_WIDE)));
                e3(MIR_OR, r(t5), r(t5), r(t4));
                e2(MIR_MOV, m(MIR_T_I64, L->nsm, cpu), r(t5));
                e2(MIR_MOV, r(gmask), r(t5));
            }
            if (xu) {
                if (keep && !direct_top) {
                    e2(MIR_MOV, r(t5), i(-xu));
                    e2(MIR_MOV, m(MIR_T_I8, L->ftop_adj, cpu), r(t5));
                    stage_adj_pending = true;
                } else {
                    fresh_top();
                    e3(MIR_ADD, r(t5), r(t2), i(-xu));
                    e3(MIR_AND, r(t5), r(t5), i(7));
                    e2(MIR_MOV, m(MIR_T_U8, L->ftop, cpu), r(t5));
                    if (!keep) {
                        vtop_valid = false;
                        xu = 0;
                    }
                }
            }
            x87_publish_notes();
        }
