    static bool emit_memory_slow_exit(ectx &e, MIR_label_t done, bool raw_access) {
        const bool exact_ci = e.nb->region || raw_access;
        if (!exact_ci) return false;
        ectx slow = e;
        emit_indexed_ci_bail(slow, e.nb, e.k);
        e.cfg_reachable = false;
        e.place(done);
        return true;
    }

    static MIR_type_t mt(u32 size) {
        return size == 1 ? MIR_T_U8 : size == 2 ? MIR_T_U16
                              : size == 4                         ? MIR_T_U32 : MIR_T_U64;
    }

    static bool window_on_dtlb_miss(const ectx &e) {
#if !defined(PC_CI_SUPERVISOR_WINDOWS)
        return e.nb->region && (e.snap & C::NSM_HOST_MMU) && (e.cpl == 3 || e.cpl == 0);
#else
        return false;
#endif
    }

    static void checked_access_site(ectx &e) {
        if (window_on_dtlb_miss(e)) e.stage_raw_access();
        else e.fault_anchor();
    }

    static void checked_access_done(ectx &e) {
        if (window_on_dtlb_miss(e)) e.clear_staged_adj();
    }

    static void fast_addr(ectx &e, u32 seg, MIR_reg_t offr, u32 size, bool write,
                          MIR_label_t Lslow, MIR_label_t Lcode = nullptr, bool force_slow = false,
                          bool preserve_nzcv = false) {
        const x86_mir_layout *L = e.L;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        force_slow |= e.block_force_slow;
#endif
        if (force_slow) { e.jmp(Lslow); return; }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        const bool diagnostic_raw =
            (!write && e.raw_read_active()) || (write && e.raw_write_active());
        if (e.lockstep_block && !diagnostic_raw) { e.jmp(Lslow); return; }
#endif
        // Win9x's CPL3 thunk shape: base 0, D/B, expand-down, valid strictly above the limit.
        const bool snap_flat =
            (e.snap & ((write ? C::NSM_FLATW0 : C::NSM_FLAT0) << seg)) != 0;
        const bool snap_ed =
            !snap_flat && (e.snap & ((write ? C::NSM_EDW0 : C::NSM_ED0) << seg)) != 0;
        const bool snap_seg =
            !snap_flat && !snap_ed &&
            (e.snap & ((write ? C::NSM_SEGW0 : C::NSM_SEG0) << seg)) != 0;
        if (!snap_flat && !snap_ed && !snap_seg) {
            e.jmp(Lslow);
            return;
        }
        e.req |= C::NSM_AC_OFF;
        if (snap_flat) {
            e.req |= (C::NSM_FLAT0 << seg) | (write ? C::NSM_FLATW0 << seg : 0u);
        } else if (snap_ed) {
            e.req |= (C::NSM_ED0 << seg) | (write ? C::NSM_EDW0 << seg : 0u);
        } else {
            e.req |= (C::NSM_SEG0 << seg) | (write ? C::NSM_SEGW0 << seg : 0u);
        }
#if X86_JIT_X64_PIN
        const MIR_insn_code_t extend = offr == e.tpiece ? MIR_MOV : MIR_UEXT32;
#else
        const MIR_insn_code_t extend = MIR_UEXT32;
#endif
        e.e2(extend, e.r(e.taddr), e.r(offr));
        if (snap_ed) { // expand-down: every byte of the access must sit strictly above the limit
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U32, e.sgd(seg, L->sg_limit), e.cpu));
            e.br(MIR_UBLE, Lslow, e.r(e.taddr), e.r(e.t0));
        } else if (snap_seg) {
            // off + size - 1 <= limit
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U32, e.sgd(seg, L->sg_limit), e.cpu));
            if (size > 1) {
                e.br(MIR_UBLT, Lslow, e.r(e.t0), e.i(size - 1));
                e.e3(MIR_SUB, e.r(e.t0), e.r(e.t0), e.i(size - 1));
            }
            e.br(MIR_UBGT, Lslow, e.r(e.taddr), e.r(e.t0));
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U32, e.sgd(seg, L->sg_base), e.cpu));
            e.e3(MIR_ADD, e.r(e.taddr), e.r(e.taddr), e.r(e.t0));
            e.e2(MIR_UEXT32, e.r(e.taddr), e.r(e.taddr));
        }
        if (e.el1_direct_read && !write) {
            if (size > 1) {
                e.e3(MIR_AND, e.r(e.t0), e.r(e.taddr), e.i(0xFFF));
                e.br_straddle_preserve(Lslow, e.t0, size, preserve_nzcv);
            }
            e.req |= C::NSM_EL1_DIRECT;
            return;
        }
        if ((e.raw_read_active() && !write) || (e.raw_write_active() && write)) {
            e.req |= C::NSM_HOST_MMU;
#if defined(PC_CI_NATIVE_RAW_BLOCK_BASE)
            e.e2(MIR_MOV, e.r(e.t3),
                 e.r(write ? e.raw_write_base : e.raw_read_base));
#else
            e.e2(MIR_MOV, e.r(e.t3),
                 e.m(MIR_T_I64, write ? L->hwrite : L->hread, e.cpu));
#endif
            e.e3(MIR_ADD, e.r(e.taddr), e.r(e.taddr), e.r(e.t3));
            return;
        }
        if (!(e.snap & C::NSM_PG)) { e.jmp(Lslow); return; }
        e.req |= C::NSM_PG;
        if (size > 1) {
            e.e3(MIR_AND, e.r(e.t0), e.r(e.taddr), e.i(0xFFF));
            e.br_straddle_preserve(Lslow, e.t0, size, preserve_nzcv);
        }
        const bool window_on_miss = window_on_dtlb_miss(e);
        MIR_label_t Lmiss = window_on_miss ? e.lab() : Lslow;
        e.e3(MIR_URSH, e.r(e.t2), e.r(e.taddr), e.i(12));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.t2), e.i(2047));
        if ((L->te_stride & (L->te_stride - 1)) == 0) {
            i64 sh = 0;
            while ((i64{1} << sh) != L->te_stride) sh++;
            e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(sh));
        } else {
            e.e2(MIR_MOV, e.r(e.t3), e.i(L->te_stride));
            e.e3(MIR_MUL, e.r(e.t0), e.r(e.t0), e.r(e.t3));
        }
        e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_I64,
                                     L->native_pointer + NP_TLB * sizeof(void *), e.cpu));
        e.e3(MIR_ADD, e.r(e.t3), e.r(e.t3), e.r(e.t0));
        e.e2(MIR_MOV, e.r(e.t0),
             e.m(MIR_T_U32, e.cpl == 3 ? L->te_user_tag : L->te_tag, e.t3));
        e.e3(MIR_ADD, e.r(e.t2), e.r(e.t2), e.i(1));
        e.br_eq_preserve(MIR_BNE, Lmiss, e.r(e.t0), e.r(e.t2), preserve_nzcv);
        e.e2(MIR_MOV, e.r(e.rmwa), e.m(MIR_T_I64, L->te_host, e.t3));
        e.br_eq_preserve(MIR_BEQ, Lmiss, e.r(e.rmwa), e.i(0), preserve_nzcv);
        if (write) {
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, L->te_perm, e.t3));
            if (e.cpl == 3) {
                e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(14));
                if (Lcode) {
                    MIR_label_t Lperm_ok = e.lab();
                    e.br_eq_preserve(MIR_BEQ, Lperm_ok, e.r(e.t0), e.i(6), preserve_nzcv);
                    e.br_eq_preserve(MIR_BNE, Lmiss, e.r(e.t0), e.i(14), preserve_nzcv);
                    e.e3(MIR_AND, e.r(e.t0), e.r(e.taddr), e.i(0xFFF));
                    e.e3(MIR_ADD, e.r(e.taddr), e.r(e.rmwa), e.r(e.t0));
                    e.e2(MIR_MOV, e.r(e.rmwe), e.r(e.t3));
                    e.jmp(Lcode);
                    e.place(Lperm_ok);
                } else {
                    e.br_eq_preserve(MIR_BNE, Lmiss, e.r(e.t0), e.i(6), preserve_nzcv);
                }
            } else { // supervisor: writable required only under CR0.WP
                MIR_label_t Lsup_code = Lcode ? e.lab() : nullptr;
                e.e3(MIR_AND, e.r(e.t2), e.r(e.t0), e.i(12));
                if (Lcode) {
                    MIR_label_t Lsup_data = e.lab();
                    e.br_eq_preserve(MIR_BEQ, Lsup_data, e.r(e.t2), e.i(4), preserve_nzcv);
                    e.br_eq_preserve(MIR_BNE, Lmiss, e.r(e.t2), e.i(12), preserve_nzcv);
                    e.jmp(Lsup_code);
                    e.place(Lsup_data);
                } else {
                    e.br_eq_preserve(MIR_BNE, Lmiss, e.r(e.t2), e.i(4), preserve_nzcv);
                }
                MIR_label_t Lok = e.lab();
                e.e3(MIR_AND, e.r(e.t2), e.r(e.t0), e.i(2));
                e.br_eq_preserve(MIR_BNE, Lok, e.r(e.t2), e.i(0), preserve_nzcv);
                e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_I32, L->cr0, e.cpu));
                e.e2(MIR_MOV, e.r(e.t2), e.i(0x10000));
                e.e3(MIR_AND, e.r(e.t2), e.r(e.t1), e.r(e.t2));
                e.br_eq_preserve(MIR_BNE, Lmiss, e.r(e.t2), e.i(0), preserve_nzcv);
                e.place(Lok);
                if (Lcode) {
                    MIR_label_t Ljoin = e.lab();
                    e.jmp(Ljoin);
                    e.place(Lsup_code);
                    MIR_label_t Lok2 = e.lab();
                    e.e3(MIR_AND, e.r(e.t2), e.r(e.t0), e.i(2));
                    e.br_eq_preserve(MIR_BNE, Lok2, e.r(e.t2), e.i(0), preserve_nzcv);
                    e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_I32, L->cr0, e.cpu));
                    e.e2(MIR_MOV, e.r(e.t2), e.i(0x10000));
                    e.e3(MIR_AND, e.r(e.t2), e.r(e.t1), e.r(e.t2));
                    e.br_eq_preserve(MIR_BNE, Lmiss, e.r(e.t2), e.i(0), preserve_nzcv);
                    e.place(Lok2);
                    e.e3(MIR_AND, e.r(e.t0), e.r(e.taddr), e.i(0xFFF));
                    e.e3(MIR_ADD, e.r(e.taddr), e.r(e.rmwa), e.r(e.t0));
                    e.e2(MIR_MOV, e.r(e.rmwe), e.r(e.t3));
                    e.jmp(Lcode);
                    e.place(Ljoin);
                }
            }
        }
        e.e3(MIR_AND, e.r(e.t0), e.r(e.taddr), e.i(0xFFF));
        e.e3(MIR_ADD, e.r(e.taddr), e.r(e.rmwa), e.r(e.t0));
        if (write) e.e2(MIR_MOV, e.r(e.rmwe), e.r(e.t3));
        if (!window_on_miss) return;
        MIR_label_t Lhit = e.lab();
        e.jmp(Lhit);
        e.place(Lmiss);
        e.req |= C::NSM_HOST_MMU;
        e.e3(MIR_URSH, e.r(e.t2), e.r(e.taddr), e.i(12));
        e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_I64, L->hflags, e.cpu));
        e.e2(MIR_MOV, e.r(e.t0), e.mi(MIR_T_U8, 0, e.t3, e.t2));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(write ? 2 : 1));
        e.br_eq_preserve(MIR_BEQ, Lslow, e.r(e.t0), e.i(0), preserve_nzcv);
        e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_I64, write ? L->hwrite : L->hread, e.cpu));
        e.e3(MIR_ADD, e.r(e.taddr), e.r(e.taddr), e.r(e.t3));
        e.place(Lhit);
    }

    static void emit_bump(ectx &e) {
    }

    enum slow_kind : u32 { SK_CACHED, SK_RD };

    static const void *read_helper(u32 size, u32 kind, bool checked = false) {
        if (size == 8) return reinterpret_cast<const void *>(&h_checked_read64);
        if (kind == SK_CACHED && checked)
            return size == 1 ? reinterpret_cast<const void *>(&h_checked_read8)
                 : size == 2  ? reinterpret_cast<const void *>(&h_checked_read16)
                             : reinterpret_cast<const void *>(&h_checked_read32);
        if (kind == SK_CACHED)
            return size == 1 ? reinterpret_cast<const void *>(&h_read8)
                 : size == 2  ? reinterpret_cast<const void *>(&h_read16)
                             : reinterpret_cast<const void *>(&h_read32);
        return size == 1 ? reinterpret_cast<const void *>(&h_rd8)
             : size == 2  ? reinterpret_cast<const void *>(&h_rd16)
                         : reinterpret_cast<const void *>(&h_rd32);
    }

    static const void *write_helper(u32 size, u32 kind, bool checked = false) {
        assert(size == 1 || size == 2 || size == 4);
        if (kind == SK_CACHED && checked)
            return size == 1 ? reinterpret_cast<const void *>(&h_checked_write8)
                 : size == 2  ? reinterpret_cast<const void *>(&h_checked_write16)
                             : reinterpret_cast<const void *>(&h_checked_write32);
        if (kind == SK_CACHED)
            return size == 1 ? reinterpret_cast<const void *>(&h_write8)
                 : size == 2  ? reinterpret_cast<const void *>(&h_write16)
                             : reinterpret_cast<const void *>(&h_write32);
        return size == 1 ? reinterpret_cast<const void *>(&h_wr8)
             : size == 2  ? reinterpret_cast<const void *>(&h_wr16)
                         : reinterpret_cast<const void *>(&h_wr32);
    }

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    static bool raw_diagnostic_block(const ectx &e) {
        return e.lockstep_block || e.raw_watch_block;
    }

    static u64 raw_write_meta(const ectx &e, u32 size) {
        const u32 site_eip = e.nb->dbg_eip + e.offs[e.k];
        return (static_cast<u64>(site_eip) << 32) |
               (static_cast<u64>(e.k & 0xffffu) << 8) | size;
    }

    static MIR_reg_t lockstep_capture_raw_linear(ectx &e, u32 seg, MIR_reg_t offset, bool write) {
        if (!raw_diagnostic_block(e)) return offset;
        const bool snap_flat =
            (e.snap & ((write ? C::NSM_FLATW0 : C::NSM_FLAT0) << seg)) != 0;
        const bool snap_ed = !snap_flat &&
            (e.snap & ((write ? C::NSM_EDW0 : C::NSM_ED0) << seg)) != 0;
        if (snap_flat || snap_ed) {
            e.e2(MIR_MOV, e.r(e.lockstep_raw_linear), e.r(offset));
        } else {
            e.e2(MIR_UEXT32, e.r(e.lockstep_raw_linear), e.r(offset));
            e.e2(MIR_MOV, e.r(e.lockstep_segment_base),
                 e.m(MIR_T_U32, e.sgd(seg, e.L->sg_base), e.cpu));
            e.e2(MIR_UEXT32, e.r(e.lockstep_segment_base),
                 e.r(e.lockstep_segment_base));
            e.e3(MIR_ADD, e.r(e.lockstep_raw_linear),
                 e.r(e.lockstep_raw_linear), e.r(e.lockstep_segment_base));
            e.e2(MIR_UEXT32, e.r(e.lockstep_raw_linear), e.r(e.lockstep_raw_linear));
        }
        return e.lockstep_raw_linear;
    }

    static bool native_load_watch_site(const ectx &e) {
        const auto &pc = e.st->memory_watch.load_eip;
        return pc && *pc == e.nb->dbg_eip + e.offs[e.k];
    }

    static void native_load_watch_capture_address(ectx &e, u32 seg, MIR_reg_t offset) {
        if (!native_load_watch_site(e)) return;
        e.e2(MIR_UEXT32, e.r(e.native_load_watch_address), e.r(offset));
        if (seg)
            e.e3(MIR_OR, e.r(e.native_load_watch_address),
                 e.r(e.native_load_watch_address), e.i(static_cast<i64>(seg) << 32));
    }

    static void native_load_watch(ectx &e, MIR_reg_t value) {
        if (!native_load_watch_site(e)) return;
        e.call_rv3(reinterpret_cast<const void *>(&h_native_watch_load), e.p_x3, value,
                   e.r(e.taddr), e.r(e.native_load_watch_address), e.r(value));
    }

    static void lockstep_raw_read(ectx &e, MIR_reg_t linear, u32 size, MIR_reg_t value) {
        if (e.lockstep_block)
            e.call_rv3(reinterpret_cast<const void *>(&h_lockstep_raw_read), e.p_x3, value,
                       e.r(linear), e.r(value), e.i(size));
    }

    static void lockstep_raw_write(ectx &e, MIR_reg_t linear, u32 size, MIR_reg_t value) {
        if (!raw_diagnostic_block(e)) return;
        if (e.raw_watch_block && !e.lockstep_block) {
            const u64 cycle_from = e.st->memory_watch.master_cycle_from;
            const u64 cycle_to = e.st->memory_watch.master_cycle_to;
            MIR_label_t Lskip = e.lab();
            e.e2(MIR_MOV, e.r(e.raw_watch_value), e.r(value));
            e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_I64, e.L->ccdl, e.cpu));
            e.e3(MIR_ADD, e.r(e.t3), e.r(e.t3), e.r(e.gbudget));
            if (cycle_from)
                e.br(MIR_UBLT, Lskip, e.r(e.t3), e.i(static_cast<i64>(cycle_from)));
            if (cycle_to != UINT64_MAX)
                e.br(MIR_UBGE, Lskip, e.r(e.t3), e.i(static_cast<i64>(cycle_to)));
            e.call_v3(reinterpret_cast<const void *>(&h_lockstep_raw_write), e.p_w,
                      e.r(linear), e.r(e.raw_watch_value), e.i(raw_write_meta(e, size)));
            e.place(Lskip);
            return;
        }
        e.call_v3(reinterpret_cast<const void *>(&h_lockstep_raw_write), e.p_w,
                  e.r(linear), e.r(value), e.i(raw_write_meta(e, size)));
    }

    static void lockstep_raw_host_write(ectx &e, MIR_reg_t host, u32 size, MIR_reg_t value) {
        if (!raw_diagnostic_block(e)) return;
        e.call_v3(reinterpret_cast<const void *>(&h_lockstep_raw_host_write), e.p_w,
                  e.r(host), e.r(value), e.i(raw_write_meta(e, size)));
    }
#else
    static MIR_reg_t lockstep_capture_raw_linear(ectx &, u32, MIR_reg_t offset, bool) {
        return offset;
    }

    static void lockstep_raw_read(ectx &, MIR_reg_t, u32, MIR_reg_t) {}
    static void lockstep_raw_write(ectx &, MIR_reg_t, u32, MIR_reg_t) {}
    static void lockstep_raw_host_write(ectx &, MIR_reg_t, u32, MIR_reg_t) {}
#endif

    static void mem_read(ectx &e, u32 seg, MIR_reg_t offr, u32 size, MIR_reg_t dst, u32 kind,
                         bool force_slow = false, bool sign32 = false) {
        MIR_label_t Lslow = e.lab(), Ldone = e.lab();
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        native_load_watch_capture_address(e, seg, offr);
#endif
        const bool raw_access = e.raw_read_active() && !force_slow
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            && !e.block_force_slow
#endif
            ;
        const MIR_reg_t raw_linear = raw_access
            ? lockstep_capture_raw_linear(e, seg, offr, false) : offr;
        const bool preserve_nzcv = X86_JIT_NZCV_CFG ? e.can_preserve_pstate_diamond()
                                                     : !raw_access && !e.x87_fault_opc;
        fast_addr(e, seg, offr, size, false, Lslow, nullptr, force_slow, preserve_nzcv);
        if (raw_access) {
            e.stage_raw_access();
        }
        if (!raw_access) checked_access_site(e);
        e.e2(MIR_MOV, e.r(dst), e.m(sign32 && size == 4 ? MIR_T_I32 : mt(size), 0, e.taddr));
        if (!raw_access) checked_access_done(e);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        native_load_watch(e, dst);
#endif
        if (raw_access) e.fault_anchor(false, dst);
        if (raw_access) {
            e.finish_raw_access();
            lockstep_raw_read(e, raw_linear, size, dst);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (sign32 && size == 4 && e.lockstep_block) e.e2(MIR_EXT32, e.r(dst), e.r(dst));
#endif
        }
        e.jmp(Ldone);
        e.place(Lslow);
        if (emit_memory_slow_exit(e, Ldone, raw_access)) return;
        const bool restore_x87_note = e.x87_fault_opc != 0;
        if (restore_x87_note) {
            e.e2(MIR_MOV, e.r(e.xprev_opc), e.m(MIR_T_U16, e.L->fopc, e.cpu));
            e.e2(MIR_MOV, e.r(e.xprev_io), e.m(MIR_T_U32, e.L->fins_off, e.cpu));
            e.e2(MIR_MOV, e.r(e.xprev_is), e.m(MIR_T_U16, e.L->fins_sel, e.cpu));
            e.e2(MIR_MOV, e.r(e.xprev_do), e.m(MIR_T_U32, e.L->fdata_off, e.cpu));
            e.e2(MIR_MOV, e.r(e.xprev_ds), e.m(MIR_T_U16, e.L->fdata_sel, e.cpu));
        }
        e.stage_fault();
        e.call_rv2(read_helper(size, kind, e.checked_read_active()), e.p_r, dst,
                   e.i(seg), e.r(offr), preserve_nzcv, true);
        e.finish_fault_helper();
        if (sign32 && size == 4) e.e2(MIR_EXT32, e.r(dst), e.r(dst));
        if (restore_x87_note) {
            e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fopc, e.cpu), e.r(e.xprev_opc));
            e.e2(MIR_MOV, e.m(MIR_T_U32, e.L->fins_off, e.cpu), e.r(e.xprev_io));
            e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fins_sel, e.cpu), e.r(e.xprev_is));
            e.e2(MIR_MOV, e.m(MIR_T_U32, e.L->fdata_off, e.cpu), e.r(e.xprev_do));
            e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fdata_sel, e.cpu), e.r(e.xprev_ds));
        }
        e.place(Ldone);
    }

    static void emit_code_offspan_check(ectx &e, u32 size, MIR_label_t Lslow) {
        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U32, e.L->te_phys, e.rmwe));
        e.e3(MIR_URSH, e.r(e.t2), e.r(e.t0), e.i(12));
        e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_I64,
                                     e.L->native_pointer + NP_CPS * sizeof(void *), e.cpu));
        e.br(MIR_BEQ, Lslow, e.r(e.t3), e.i(0));
        e.e3(MIR_LSH, e.r(e.t5), e.r(e.t2), e.i(3));
        e.e3(MIR_ADD, e.r(e.t3), e.r(e.t3), e.r(e.t5));
        e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_I64, 0, e.t3));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.taddr), e.i(0xFFF));
        e.e3(MIR_URSH, e.r(e.t2), e.r(e.t0), e.i(6));
        e.e2(MIR_MOV, e.r(e.t4), e.i(1));
        e.e3(MIR_LSH, e.r(e.t4), e.r(e.t4), e.r(e.t2));
        if (size > 1) {
            e.e3(MIR_ADD, e.r(e.t0), e.r(e.t0), e.i(size - 1));
            e.e3(MIR_URSH, e.r(e.t0), e.r(e.t0), e.i(6));
            e.e2(MIR_MOV, e.r(e.t2), e.i(1));
            e.e3(MIR_LSH, e.r(e.t2), e.r(e.t2), e.r(e.t0));
            e.e3(MIR_OR, e.r(e.t4), e.r(e.t4), e.r(e.t2));
        }
        e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.r(e.t4));
        e.br(MIR_BNE, Lslow, e.r(e.t5), e.i(0));
    }

    static void emit_code_offspan_store(ectx &e, u32 size, MIR_reg_t valr,
                                         MIR_label_t Lslow) {
        emit_code_offspan_check(e, size, Lslow);
        e.fault_anchor();
        e.e2(MIR_MOV, e.m(mt(size), 0, e.taddr), e.r(valr));
#if defined(PC_CI_RUNTIME_PROFILES)
        e.census_bump(&e.st->sc_code_offspan, 1);
#endif
    }

    static void mem_write(ectx &e, u32 seg, MIR_reg_t offr, u32 size, MIR_reg_t valr, u32 kind,
                          bool force_slow = false) {
        MIR_label_t Lslow = e.lab(), Ldone = e.lab();
        const bool raw_access = e.raw_write_active() && !force_slow
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            && !e.block_force_slow
#endif
            ;
        if (!raw_access && !e.nb->region) e.begin_self_write_watch();
        const MIR_reg_t raw_linear = raw_access
            ? lockstep_capture_raw_linear(e, seg, offr, true) : offr;
        const bool code_offspan = true;
        MIR_label_t Lcode = force_slow || raw_access
                                ? nullptr
                                : (code_offspan ? e.lab() : nullptr);
        bool preserve_nzcv = X86_JIT_NZCV_CFG && e.can_preserve_pstate_diamond();
        if (!X86_JIT_NZCV_CFG)
            preserve_nzcv = !raw_access && !Lcode && !e.x87_fault_opc;
        const bool checked_graph_slow = e.nb->region && !raw_access && !code_offspan;
        fast_addr(e, seg, offr, size, true, Lslow, Lcode, force_slow || checked_graph_slow, preserve_nzcv);
        if (raw_access) e.stage_raw_access();
        else checked_access_site(e);
        e.e2(MIR_MOV, e.m(mt(size), 0, e.taddr), e.r(valr));
        if (raw_access) {
            e.clear_staged_adj();
            lockstep_raw_write(e, raw_linear, size, valr);
        }
        else {
            checked_access_done(e);
            emit_bump(e);
        }
        e.jmp(Ldone);
        if (Lcode) {
            e.place(Lcode);
            emit_code_offspan_store(e, size, valr, Lslow);
            e.jmp(Ldone);
        }
        e.place(Lslow);
        if (emit_memory_slow_exit(e, Ldone, raw_access)) return;
        e.stage_fault();
        const bool checked = e.checked_write_active();
        if (size == 8) {
            e.call_rv3(checked
                           ? reinterpret_cast<const void *>(&h_checked_write_resolve)
                           : reinterpret_cast<const void *>(&h_write_resolve), e.p_x3, e.t0,
                       e.i(seg), e.r(offr), e.i(8), preserve_nzcv, !checked);
            e.finish_fault_helper();
            e.stage_fault();
            e.call_v1(reinterpret_cast<const void *>(&h_rmw_commit64), e.p_c1,
                      e.r(valr), preserve_nzcv, true);
        } else {
            e.call_v3(write_helper(size, kind, checked), e.p_w,
                      e.i(seg), e.r(offr), e.r(valr), preserve_nzcv, !checked);
        }
        e.finish_fault_helper();
        e.place(Ldone);
    }

    static void mem_read_f32(ectx &e, u32 seg, MIR_reg_t offr, MIR_reg_t dstf, u32 kind) {
        if (e.nb->region) {
            mem_read(e, seg, offr, 4, e.ores, kind);
            e.e2(MIR_I2FB, e.r(dstf), e.r(e.ores));
            return;
        }
        MIR_label_t Lslow = e.lab(), Ldone = e.lab();
        const bool raw_access = e.raw_read_active()
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            && !e.block_force_slow
#endif
            ;
        const MIR_reg_t raw_linear = raw_access
            ? lockstep_capture_raw_linear(e, seg, offr, false) : offr;
        fast_addr(e, seg, offr, 4, false, Lslow);
        if (raw_access) e.stage_raw_access();
        else e.fault_anchor();
        e.e2(MIR_FMOV, e.r(dstf), e.m(MIR_T_F, 0, e.taddr));
        if (raw_access) {
            e.clear_staged_adj();
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (e.lockstep_block) {
                e.e2(MIR_F2IB, e.r(e.t5), e.r(dstf));
                lockstep_raw_read(e, raw_linear, 4, e.t5);
            }
#endif
        }
        e.jmp(Ldone);
        e.place(Lslow);
        if (emit_memory_slow_exit(e, Ldone, raw_access)) return;
        e.stage_fault();
        e.call_rv2(read_helper(4, kind, e.checked_read_active()), e.p_r, e.t0,
                   e.i(seg), e.r(offr), true, true);
        e.finish_fault_helper();
        e.e2(MIR_I2FB, e.r(dstf), e.r(e.t0));
        e.place(Ldone);
    }

    static void mem_write_f32(ectx &e, u32 seg, MIR_reg_t offr, MIR_reg_t valf, u32 kind) {
        if (e.nb->region) {
            e.e2(MIR_F2IB, e.r(e.ores), e.r(valf));
            mem_write(e, seg, offr, 4, e.ores, kind);
            return;
        }
        MIR_label_t Lslow = e.lab(), Ldone = e.lab();
        const bool raw_access = e.raw_write_active()
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            && !e.block_force_slow
#endif
            ;
        const MIR_reg_t raw_linear = raw_access
            ? lockstep_capture_raw_linear(e, seg, offr, true) : offr;
        fast_addr(e, seg, offr, 4, true, Lslow);
        if (raw_access) e.stage_raw_access();
        else e.fault_anchor();
        e.e2(MIR_FMOV, e.m(MIR_T_F, 0, e.taddr), e.r(valf));
        if (raw_access) {
            e.clear_staged_adj();
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (raw_diagnostic_block(e)) {
                e.e2(MIR_F2IB, e.r(e.t5), e.r(valf));
                lockstep_raw_write(e, raw_linear, 4, e.t5);
            }
#endif
        }
        else emit_bump(e);
        e.jmp(Ldone);
        e.place(Lslow);
        if (emit_memory_slow_exit(e, Ldone, raw_access)) return;
        e.stage_fault();
        e.e2(MIR_F2IB, e.r(e.t5), e.r(valf));
        const bool checked = e.checked_write_active();
        e.call_v3(write_helper(4, kind, checked), e.p_w,
                  e.i(seg), e.r(offr), e.r(e.t5), true, !checked);
        e.finish_fault_helper();
        e.place(Ldone);
    }

    static void mem_rmw_resolve(ectx &e, u32 seg, MIR_reg_t offr, u32 size, MIR_reg_t dst) {
        MIR_label_t Lslow = e.lab(), Ldone = e.lab();
        const bool raw_access = e.raw_write_active()
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            && !e.block_force_slow
#endif
            ;
        if (!raw_access && !e.nb->region) e.begin_self_write_watch();
        const bool code_offspan = true;
        MIR_label_t Lcode = !raw_access && code_offspan ? e.lab() : nullptr;
        const MIR_reg_t raw_linear = raw_access
            ? lockstep_capture_raw_linear(e, seg, offr, true) : offr;
        const bool preserve_nzcv = X86_JIT_NZCV_CFG ? e.can_preserve_pstate_diamond()
                                                     : !raw_access && !e.x87_fault_opc;
        fast_addr(e, seg, offr, size, true, Lslow, Lcode, false, preserve_nzcv);
        if (raw_access) e.stage_raw_access();
        else checked_access_site(e);
        e.e2(MIR_MOV, e.r(dst), e.m(mt(size), 0, e.taddr));
        if (raw_access) {
            e.clear_staged_adj();
            lockstep_raw_read(e, raw_linear, size, dst);
        } else {
            checked_access_done(e);
        }
        if (raw_access && (e.snap & C::NSM_WRITE_LOAD_PROVES_WRITE)) {
            e.fault_anchor(false, dst);
            e.req |= C::NSM_WRITE_LOAD_PROVES_WRITE;
        } else if (raw_access) {
            e.e2(MIR_MOV, e.r(e.raw_probe), e.r(dst));
            e.stage_raw_access();
#if defined(PC_CI_ONE_WINDOW)
            MIR_op_t old_value = e.m(mt(size), 0, e.taddr);
            old_value.u.mem.alias = MIR_alias(e.mc, "old_value");
            e.e2(MIR_MOV, old_value, e.r(e.raw_probe));
#else
            e.e2(MIR_MOV, e.m(mt(size), 0, e.taddr), e.r(e.raw_probe));
#endif
            e.clear_staged_adj();
        }
        e.e2(MIR_MOV, e.r(e.rmwa), e.r(e.taddr));
        e.e2(MIR_MOV, e.r(e.rmwm), e.i(raw_access ? 2 : 0));
        e.jmp(Ldone);
        if (Lcode) {
            e.place(Lcode);
            emit_code_offspan_check(e, size, Lslow);
            e.fault_anchor();
            e.e2(MIR_MOV, e.r(dst), e.m(mt(size), 0, e.taddr));
            e.e2(MIR_MOV, e.r(e.rmwa), e.r(e.taddr));
            e.e2(MIR_MOV, e.r(e.rmwm), e.i(0));
            e.jmp(Ldone);
        }
        e.place(Lslow);
        if (emit_memory_slow_exit(e, Ldone, raw_access)) return;
        e.stage_fault();
        const bool checked = e.checked_write_active();
        const void *f = size == 1 ? reinterpret_cast<const void *>(
                                       checked ? &h_checked_rmw_resolve8 : &h_rmw_resolve8)
                      : size == 2           ? reinterpret_cast<const void *>(
                                       checked ? &h_checked_rmw_resolve16 : &h_rmw_resolve16)
                      : size == 4           ? reinterpret_cast<const void *>(
                                       checked ? &h_checked_rmw_resolve32 : &h_rmw_resolve32)
                                  : reinterpret_cast<const void *>(
                                       checked ? &h_checked_rmw_resolve64 : &h_rmw_resolve64);
        e.call_rv2(f, e.p_r, dst, e.i(seg), e.r(offr), preserve_nzcv, !checked);
        e.finish_fault_helper();
        MIR_label_t Lcanonical_commit = e.lab();
        e.e2(MIR_MOV, e.r(e.rmwa), e.m(MIR_T_I64, e.L->rmw_direct_host, e.cpu));
        e.br(MIR_BEQ, Lcanonical_commit, e.r(e.rmwa), e.i(0));
        e.e2(MIR_MOV, e.r(e.rmwm), e.i(3));
        e.jmp(Ldone);
        e.place(Lcanonical_commit);
        e.e2(MIR_MOV, e.r(e.rmwm), e.i(1));
        e.place(Ldone);
    }

    static void mem_commit_retained(ectx &e, u32 size, MIR_reg_t valr, MIR_reg_t target = 0,
                                    MIR_reg_t linear = 0, i64 offset = 0) {
        if (!target) target = e.rmwa;
        const bool window_target = !e.raw_write_active() && window_on_dtlb_miss(e);
        if (e.raw_write_active() || window_target) e.stage_raw_access(1);
        else e.fault_anchor();
        e.e2(MIR_MOV, e.m(mt(size), offset, target), e.r(valr));
        if (e.raw_write_active()) {
            e.clear_staged_adj();
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (!linear) linear = e.lockstep_raw_linear;
            if (offset) {
                e.e3(MIR_ADD, e.r(e.t4), e.r(linear), e.i(offset));
                linear = e.t4;
            }
            lockstep_raw_write(e, linear, size, valr);
#else
#endif
        } else {
            if (window_target) e.clear_staged_adj();
            emit_bump(e);
        }
    }

    static bool resolve_retains(const ectx &e) {
        return e.nb->region || (e.raw_write_active()
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            && !e.block_force_slow
#endif
            );
    }

    static void mem_rmw_commit(ectx &e, u32 size, MIR_reg_t valr) {
        if (resolve_retains(e)) {
            mem_commit_retained(e, size, valr);
            return;
        }
        MIR_label_t Lslow = e.lab(), Lraw = e.lab(), Ldirect = e.lab(), Ldone = e.lab();
        e.br(MIR_BEQ, Lraw, e.r(e.rmwm), e.i(2));
        e.br(MIR_BEQ, Ldirect, e.r(e.rmwm), e.i(3));
        e.br(MIR_BNE, Lslow, e.r(e.rmwm), e.i(0));
        e.fault_anchor();
        e.e2(MIR_MOV, e.m(mt(size), 0, e.rmwa), e.r(valr));
        emit_bump(e);
        e.jmp(Ldone);
        e.place(Lraw);
        if (e.raw_write_active()) e.stage_raw_access(1);
        e.e2(MIR_MOV, e.m(mt(size), 0, e.rmwa), e.r(valr));
        if (e.raw_write_active()) {
            e.clear_staged_adj();
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            lockstep_raw_write(e, e.lockstep_raw_linear, size, valr);
#endif
        }
        e.jmp(Ldone);
        e.place(Ldirect);
        e.e2(MIR_MOV, e.m(mt(size), 0, e.rmwa), e.r(valr));
        e.jmp(Ldone);
        e.place(Lslow);
        const void *f = size == 1 ? reinterpret_cast<const void *>(&h_rmw_commit8)
                      : size == 2           ? reinterpret_cast<const void *>(&h_rmw_commit16)
                      : size == 4           ? reinterpret_cast<const void *>(&h_rmw_commit32)
                                  : reinterpret_cast<const void *>(&h_rmw_commit64);
        e.call_v1(f, e.p_c1, e.r(valr), true, true);
        e.place(Ldone);
    }

    static void mem_write_resolve(ectx &e, u32 seg, MIR_reg_t offr, u32 size) {
        MIR_label_t Lslow = e.lab(), Ldone = e.lab();
        const bool raw_access = e.raw_write_active()
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            && !e.block_force_slow
#endif
            ;
        if (!raw_access && !e.nb->region) e.begin_self_write_watch();
        const bool code_offspan = true;
        MIR_label_t Lcode = !raw_access && code_offspan ? e.lab() : nullptr;
        if (raw_access) (void)lockstep_capture_raw_linear(e, seg, offr, true);
        const bool preserve_nzcv = !raw_access && !e.x87_fault_opc;
        const bool checked_graph_slow = e.nb->region && !raw_access && !code_offspan;
        fast_addr(e, seg, offr, size, true, Lslow, Lcode, checked_graph_slow, preserve_nzcv);
        if (raw_access) {
            e.stage_raw_access();
            e.e2(MIR_MOV, e.r(e.raw_probe), e.m(mt(size), 0, e.taddr));
            if (e.snap & C::NSM_WRITE_LOAD_PROVES_WRITE)
                e.fault_anchor(false, e.raw_probe);
            e.clear_staged_adj();
            if (e.snap & C::NSM_WRITE_LOAD_PROVES_WRITE) {
                e.req |= C::NSM_WRITE_LOAD_PROVES_WRITE;
            } else {
                e.stage_raw_access();
#if defined(PC_CI_ONE_WINDOW)
                MIR_op_t old_value = e.m(mt(size), 0, e.taddr);
                old_value.u.mem.alias = MIR_alias(e.mc, "old_value");
                e.e2(MIR_MOV, old_value, e.r(e.raw_probe));
#else
                e.e2(MIR_MOV, e.m(mt(size), 0, e.taddr), e.r(e.raw_probe));
#endif
                e.clear_staged_adj();
            }
        }
        e.e2(MIR_MOV, e.r(e.rmwa), e.r(e.taddr));
        e.e2(MIR_MOV, e.r(e.rmwm), e.i(raw_access ? 2 : 0));
        e.jmp(Ldone);
        if (Lcode) {
            e.place(Lcode);
            emit_code_offspan_check(e, size, Lslow);
            e.e2(MIR_MOV, e.r(e.rmwa), e.r(e.taddr));
            e.e2(MIR_MOV, e.r(e.rmwm), e.i(0));
            e.jmp(Ldone);
        }
        e.place(Lslow);
        if (emit_memory_slow_exit(e, Ldone, raw_access)) return;
        e.stage_fault();
        const bool checked = e.checked_write_active();
        e.call_rv3(checked
                       ? reinterpret_cast<const void *>(&h_checked_write_resolve)
                       : reinterpret_cast<const void *>(&h_write_resolve), e.p_x3, e.t0,
                   e.i(seg), e.r(offr), e.i(size), preserve_nzcv, !checked);
        e.finish_fault_helper();
        e.e2(MIR_MOV, e.r(e.rmwm), e.i(1));
        e.place(Ldone);
    }

    static void mem_write_commit(ectx &e, u32 size, MIR_reg_t valr) { mem_rmw_commit(e, size, valr); }