// Every exception masked, FTZ and DAZ clear, FPCR holding MXCSR.RC: IEEE arithmetic gives x86's
// result for every operand that does not end in a NaN, denormals, infinities, overflow and
// underflow alike. MXCSR's OE, UE, ZE and DE, and IE: on AArch64 the host's FPSR keeps all of
// them but DE.
#if defined(__aarch64__)
    static bool sse_promoted_cell(const ectx &e, u32 k) {
        return checked_write_cell(e.nb->sse_exact_cells, e.nb->ci_cell(k));
    }

    static bool sse_exact_cell(const ectx &e, u32 k) { return e.st->sse_exact_arms || sse_promoted_cell(e, k); }

    static void sse_cold_exit(ectx &e, native_block *nb, u32 k) {
        e.e2(MIR_MOV, e.r(e.t0), e.i(1));
        e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->sse_cold_exit, e.cpu), e.r(e.t0));
        emit_indexed_ci_bail(e, nb, k);
    }

    static MIR_reg_t v128_temp(ectx &e, const char *) { return e.temp(MIR_T_V128); }
    static MIR_reg_t v128_int(ectx &e, const char *) { return e.temp(MIR_T_I64); }

    static void vop(ectx &e, MIR_insn_code_t code, MIR_reg_t d) {
        e.put(MIR_new_insn(e.mc, code, e.r(d)));
    }

    static void vop(ectx &e, MIR_insn_code_t code, MIR_reg_t d, MIR_reg_t a) {
        e.put(MIR_new_insn(e.mc, code, e.r(d), e.r(a)));
    }

    static void vop(ectx &e, MIR_insn_code_t code, MIR_reg_t d, MIR_reg_t a, MIR_reg_t b) {
        e.put(MIR_new_insn(e.mc, code, e.r(d), e.r(a), e.r(b)));
    }

    static void vopi(ectx &e, MIR_insn_code_t code, MIR_reg_t d, MIR_reg_t a, i64 imm) {
        e.put(MIR_new_insn(e.mc, code, e.r(d), e.r(a), e.i(imm)));
    }

    static MIR_reg_t xmm_home(ectx &e, u32 n) {
        if (!e.xmm_v[n]) {
            char name[16];
            std::snprintf(name, sizeof name, "sse_xmm%u", n);
            e.xmm_v[n] = MIR_new_func_reg(e.mc, e.fi->u.func, MIR_T_V128, name);
        }
        return e.xmm_v[n];
    }

    static MIR_op_t xmm_bank(ectx &e, u32 n) { return e.xmm_bank_op(n); }

    static MIR_reg_t xmm_read(ectx &e, u32 n) {
        n &= 7;
        const auto v = xmm_home(e, n);
        if (!e.xmm_valid[n]) {
            e.put(MIR_new_insn(e.mc, MIR_VMOV, e.r(v), xmm_bank(e, n)));
            e.xmm_valid[n] = true;
        }
        return v;
    }

    static void xmm_write(ectx &e, u32 n, MIR_reg_t value) {
        n &= 7;
        const auto v = xmm_home(e, n);
        if (value != v) vop(e, MIR_VMOV, v, value);
        e.xmm_note_write();
        e.xmm_valid[n] = true;
        e.xmm_dirty[n] = true;
    }

    static void xmm_homes(ectx &e) {
        for (u32 n = 0; n < 8; ++n) xmm_home(e, n);
    }

    static MIR_reg_t v128_address(ectx &e, const cell_t &c) {
        emit_ea(e, c);
        if (!c.asize32) e.e2(MIR_UEXT16, e.r(e.tea), e.r(e.tea));
        const auto address = v128_int(e, "address");
        e.e2(MIR_MOV, e.r(address), e.r(e.tea));
        return address;
    }

    // A 32-bit lane value AArch64's MOVI encodes: imm8 shifted left by 0, 8, 16 or 24, or by 8 or 16
    // with ones shifted in (MVNI encodes the inverses).
    static bool v128_movi_lane(u32 v) {
        if ((v & 0xffff00ffu) == 0xffu || (v & 0xff00ffffu) == 0xffffu) return true;
        for (u32 s = 0; s < 32; s += 8)
            if (!(v & ~(0xffu << s))) return true;
        return false;
    }

    static MIR_reg_t v128_splat(ectx &e, u32 lane, const char *name) {
        const auto v = v128_temp(e, name);
        if (v128_movi_lane(lane) || v128_movi_lane(~lane)) {
            e.put(MIR_new_insn(e.mc, MIR_VMOVI32, e.r(v), e.i(lane)));
            return v;
        }
        const auto bits = v128_int(e, name);
        e.e2(MIR_MOV, e.r(bits), e.i(lane));
        vop(e, MIR_VDUP32, v, bits);
        return v;
    }

    static MIR_reg_t v128_load(ectx &e, const cell_t &c, u32 bytes, MIR_label_t rare, bool aligned) {
        const auto address = v128_address(e, c);
        if (aligned) sse_alignment(e, c, address, 15, rare);
        return v128_read(e, c, address, bytes);
    }

    static MIR_reg_t v128_read(ectx &e, const cell_t &c, MIR_reg_t address, u32 bytes) {
        const auto lo = v128_int(e, "load_lo");
        mem_read(e, ea_seg(c), address, bytes == 4 ? 4 : 8, lo, SK_CACHED);
        MIR_reg_t hi = MIR_NON_VAR;
        if (bytes == 16) {
            hi = v128_int(e, "load_hi");
            e.e3(MIR_ADDS, e.r(e.tea), e.r(address), e.i(8));
            mem_read(e, ea_seg(c), e.tea, 8, hi, SK_CACHED);
        }
        const auto v = v128_temp(e, "load");
        vop(e, bytes == 4 ? MIR_VFROMI32 : MIR_VFROMI64, v, lo);
        if (hi != MIR_NON_VAR) vop(e, MIR_VINSHI64, v, v, hi);
        return v;
    }

    // All 16 bytes in one host store: a store that faults on either page changes neither, on the
    // M4 and the Quest's A78C.
    static void v128_store_raw(ectx &e, u32 seg, MIR_reg_t address, MIR_reg_t v) {
        MIR_label_t Lslow = e.lab(), Ldone = e.lab();
        const MIR_reg_t raw_linear = lockstep_capture_raw_linear(e, seg, address, true);
        fast_addr(e, seg, address, 16, true, Lslow);
        e.stage_raw_access();
        e.put(MIR_new_insn(e.mc, MIR_VMOV, e.m(MIR_T_V128, 0, e.taddr), e.r(v)));
        e.clear_staged_adj();
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        const auto lo = v128_int(e, "store_lo"), hi = v128_int(e, "store_hi");
        vop(e, MIR_VEXTLO64, lo, v);
        vop(e, MIR_VEXTHI64, hi, v);
        lockstep_raw_write(e, raw_linear, 8, lo);
        e.e3(MIR_ADD, e.r(e.t4), e.r(raw_linear), e.i(8));
        lockstep_raw_write(e, e.t4, 8, hi);
#else
#endif
        e.jmp(Ldone);
        e.place(Lslow);
        emit_memory_slow_exit(e, Ldone, true);
    }

    static void v128_store(ectx &e, const cell_t &c, MIR_reg_t v, u32 bytes, MIR_label_t rare,
                           bool aligned, bool high = false) {
        const auto address = v128_address(e, c);
        if (aligned) sse_alignment(e, c, address, 15, rare);
        const bool raw_access = e.raw_write_active()
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            && !e.block_force_slow
#endif
            ;
        if (bytes == 16 && raw_access) {
            v128_store_raw(e, ea_seg(c), address, v);
            return;
        }
        if (bytes == 16 && resolve_retains(e)) {
            // An aligned 16 bytes lie in one page.
            const auto lo = v128_int(e, "store_lo"), hi = v128_int(e, "store_hi");
            vop(e, MIR_VEXTLO64, lo, v);
            vop(e, MIR_VEXTHI64, hi, v);
            if (aligned) {
                mem_write_resolve(e, ea_seg(c), address, 16);
                mem_commit_retained(e, 8, lo);
                mem_commit_retained(e, 8, hi, 0, 0, 8);
                return;
            }
            mem_write_resolve(e, ea_seg(c), address, 8);
            const auto low_target = v128_int(e, "store_lo_target");
            e.e2(MIR_MOV, e.r(low_target), e.r(e.rmwa));
            MIR_reg_t low_linear = 0;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            low_linear = v128_int(e, "store_lo_linear");
            e.e2(MIR_MOV, e.r(low_linear), e.r(e.lockstep_raw_linear));
#endif
            e.e3(MIR_ADDS, e.r(e.tea), e.r(address), e.i(8));
            mem_write_resolve(e, ea_seg(c), e.tea, 8);
            mem_commit_retained(e, 8, lo, low_target, low_linear);
            mem_commit_retained(e, 8, hi);
            return;
        }
        if (bytes == 16)
            for (u32 n = 0; n < 16; n += 8) {
                e.e3(MIR_ADDS, e.r(e.tea), e.r(address), e.i(n));
                mem_write_resolve(e, ea_seg(c), e.tea, 8);
            }
        const auto lo = v128_int(e, "store_lo");
        if (bytes == 4) e.put(MIR_new_insn(e.mc, MIR_VEXT32, e.r(lo), e.r(v), e.i(0)));
        else vop(e, high ? MIR_VEXTHI64 : MIR_VEXTLO64, lo, v);
        mem_write(e, ea_seg(c), address, bytes == 4 ? 4 : 8, lo, SK_CACHED);
        if (bytes == 16) {
            const auto hi = v128_int(e, "store_hi");
            vop(e, MIR_VEXTHI64, hi, v);
            e.e3(MIR_ADDS, e.r(e.tea), e.r(address), e.i(8));
            mem_write(e, ea_seg(c), e.tea, 8, hi, SK_CACHED);
        }
    }

    // V128_PE: PE set and PM masked. V128_MASKED: every exception masked and FTZ and DAZ clear.
    enum : u32 { V128_PE = 1, V128_MASKED = 2, V128_RC = 4 };
    static MIR_reg_t v128_gate(ectx &e, u32 needs) {
        if (e.sse_gates_valid & (1u << needs)) return e.sse_gates[needs];
        const auto bad = v128_int(e, "gate"), t = v128_int(e, "gate_t");
        e.e2(MIR_MOV, e.r(bad), e.i(0));
        MIR_reg_t control = MIR_NON_VAR;
        if (needs & (V128_PE | V128_MASKED | V128_RC)) {
            control = v128_int(e, "gate_mxcsr");
            e.e2(MIR_MOV, e.r(control), e.m(MIR_T_U32, e.L->mxcsr, e.cpu));
        }
        if (needs & V128_PE) {
            e.e3(MIR_AND, e.r(t), e.r(control), e.i(0x1020));
            e.e3(MIR_XOR, e.r(t), e.r(t), e.i(0x1020));
            e.e3(MIR_OR, e.r(bad), e.r(bad), e.r(t));
        }
        if (needs & V128_MASKED) {
            e.e3(MIR_AND, e.r(t), e.r(control), e.i(0x9fc0));
            e.e3(MIR_XOR, e.r(t), e.r(t), e.i(0x1f80));
            e.e3(MIR_OR, e.r(bad), e.r(bad), e.r(t));
        }
        if (needs & V128_RC) {
            e.e2(MIR_MOV, e.r(t), e.m(MIR_T_U8, e.L->fhost_rounding_applied, e.cpu));
            const auto rc = v128_int(e, "gate_rc");
            e.e3(MIR_URSH, e.r(rc), e.r(control), e.i(13));
            e.e3(MIR_AND, e.r(rc), e.r(rc), e.i(3));
            e.e3(MIR_XOR, e.r(t), e.r(t), e.r(rc));
            const auto invalid = v128_int(e, "gate_invalid");
            e.e2(MIR_MOV, e.r(invalid), e.m(MIR_T_U8, e.L->fhost_control_valid, e.cpu));
            e.e3(MIR_XOR, e.r(invalid), e.r(invalid), e.i(1));
            e.e3(MIR_OR, e.r(t), e.r(t), e.r(invalid));
            if (!e.region_x87) {
                const auto installed = e.lab();
                e.br(MIR_BEQ, installed, e.r(t), e.i(0));
                e.call_direct_rv0(reinterpret_cast<const void *>(&h_sse_apply_rounding), e.t0);
                e.e3(MIR_OR, e.r(bad), e.r(bad), e.r(e.t0));
                e.place(installed);
                e.x87_host_control_clean = false;
                e.sse_gates_valid = 0;
            } else {
                e.e3(MIR_OR, e.r(bad), e.r(bad), e.r(t));
            }
        }
        e.sse_gates[needs] = bad;
        e.sse_gates_valid |= static_cast<u16>(1u << needs);
        return bad;
    }

    // PE: once set it stays set.
    static u32 v128_arithmetic_needs(const ectx &e) {
        return V128_PE | (e.sse_fast ? V128_MASKED : 0u) | V128_RC;
    }

    static MIR_reg_t v128_zero_lanes(ectx &e, MIR_reg_t v, MIR_reg_t zero) {
        const auto w = v128_temp(e, "zero_w");
        vopi(e, MIR_VSHL32I, w, v, 1);
        vop(e, MIR_VCMEQ32, w, w, zero);
        return w;
    }

    // zero, or normal and below `below` in magnitude: with w = bits << 1, w == 0, or
    // 2^24 <= w < below << 1.
    static void v128_input(ectx &e, MIR_reg_t ok, MIR_reg_t v, MIR_reg_t zero,
                           u32 below = 0x7f800000) {
        const auto w = v128_temp(e, "in_w"), t = v128_temp(e, "in_t");
        vopi(e, MIR_VSHL32I, w, v, 1);
        vop(e, MIR_VSUB32, t, w, v128_splat(e, 0x01000000, "in_min"));
        vop(e, MIR_VCMHI32, t, v128_splat(e, (below << 1) - 0x01000000u, "in_span"), t);
        vop(e, MIR_VCMEQ32, w, w, zero);
        vop(e, MIR_VOR, t, t, w);
        vop(e, MIR_VAND, ok, ok, t);
    }
    enum v128_zero_rule { V128_ZERO_ANY, V128_ZERO_MASK };
    // normal with an exponent of 2 or more and below 2^127. An overflow under a directed RC gives
    // FLT_MAX.
    static void v128_result(ectx &e, MIR_reg_t ok, MIR_reg_t v, MIR_reg_t zero,
                            v128_zero_rule rule, MIR_reg_t zero_ok = MIR_NON_VAR) {
        const auto w = v128_temp(e, "out_w"), t = v128_temp(e, "out_t");
        vopi(e, MIR_VSHL32I, w, v, 1);
        vop(e, MIR_VSUB32, t, w, v128_splat(e, 0x02000000, "out_min"));
        vop(e, MIR_VCMHI32, t, v128_splat(e, 0xfe000000u - 0x02000000u, "out_span"), t);
        vop(e, MIR_VCMEQ32, w, w, zero);
        if (rule == V128_ZERO_MASK) vop(e, MIR_VAND, w, w, zero_ok);
        vop(e, MIR_VOR, t, t, w);
        vop(e, MIR_VAND, ok, ok, t);
    }

    // FCMEQ would signal Invalid on a signaling NaN; a NaN being bits << 1 above 0xff000000.
    static void v128_ordered(ectx &e, MIR_reg_t ok, MIR_reg_t v, bool scalar = false) {
        const auto t = v128_temp(e, "ordered");
        if (scalar) {
            const auto w = v128_temp(e, "ordered_w");
            vopi(e, MIR_VSHL32I, w, v, 1);
            vop(e, MIR_VCMHI32, t, w, v128_splat(e, 0xff000000u, "ordered_nan"));
            vop(e, MIR_VANDN, ok, t, ok);
            return;
        }
        vop(e, MIR_VFCMEQ32, t, v, v);
        vop(e, MIR_VAND, ok, ok, t);
    }

    // RCPPS/RCPSS (0F 53), RSQRTPS/RSQRTSS (0F 52): the console's estimates (x86_sse_estimates.h), a lane at a time from its
    // table. MXCSR has no part in them. ok: the operand is normal, below 2^126 for RCP and positive for RSQRT; the
    // result is normal then.
    static void v128_estimate(ectx &e, u8 op, MIR_reg_t ok, MIR_reg_t result, MIR_reg_t src, bool scalar) {
        const bool root = op == 0x52;
        const auto w = v128_temp(e, "estimate_w"), t = v128_temp(e, "estimate_t");
        if (root) vop(e, MIR_VSUB32, t, src, v128_splat(e, 0x00800000, "estimate_root_min"));
        else {
            vopi(e, MIR_VSHL32I, w, src, 1);
            vop(e, MIR_VSUB32, t, w, v128_splat(e, 0x01000000, "in_min"));
        }
        const auto span = root ? v128_splat(e, 0x7f000000, "estimate_root_span") : v128_splat(e, 0xfc000000u, "estimate_span");
        const auto scale = v128_temp(e, "estimate_scale"), in = v128_temp(e, "estimate_in");
        vop(e, MIR_VCMHI32, in, span, t);
        if (root) {
            vopi(e, MIR_VUSHR32I, scale, t, 24);
            vopi(e, MIR_VSHL32I, scale, scale, 23);
        } else {
            vopi(e, MIR_VUSHR32I, scale, src, 23); // the sign too: it comes out of the difference
            vopi(e, MIR_VSHL32I, scale, scale, 23);
        }
        vop(e, MIR_VAND, ok, ok, in);
        const auto entries = v128_temp(e, "estimate_entries");
        if (scalar) vop(e, MIR_VZERO, entries);
        for (u32 half = 0; half < (scalar ? 1u : 2u); ++half) {
            const auto pair = v128_int(e, "estimate_pair"), both = v128_int(e, "estimate_both");
            vop(e, half ? MIR_VEXTHI64 : MIR_VEXTLO64, pair, src);
            for (u32 lane = 0; lane < (scalar ? 1u : 2u); ++lane) {
                const auto entry = v128_int(e, "estimate_entry");
                e.e3(MIR_URSH, e.r(entry), e.r(pair), e.i(lane * 32 + (root ? 13 : 12)));
                e.e3(MIR_AND, e.r(entry), e.r(entry), e.i(0x7ff));
                e.e2(MIR_MOV, e.r(entry), MIR_new_mem_op(e.mc, MIR_T_U16, e.L->estimates + (root ? 4096 : 0), e.cpu, entry, 2));
                if (!lane) e.e2(MIR_MOV, e.r(both), e.r(entry));
                else {
                    e.e3(MIR_LSH, e.r(entry), e.r(entry), e.i(32));
                    e.e3(MIR_OR, e.r(both), e.r(both), e.r(entry));
                }
            }
            if (scalar) e.put(MIR_new_insn(e.mc, MIR_VINS32, e.r(entries), e.r(entries), e.r(both), e.i(0)));
            else if (!half) e.put(MIR_new_insn(e.mc, MIR_VFROMI64, e.r(entries), e.r(both)));
            else vop(e, MIR_VINSHI64, entries, entries, both);
        }
        vopi(e, MIR_VSHL32I, entries, entries, 11);
        vop(e, MIR_VADD32, entries, entries, root ? v128_splat(e, 0x5e800000, "estimate_root_base") : v128_splat(e, 0x7e800000, "estimate_base"));
        vop(e, MIR_VSUB32, result, entries, scale);
    }

    // CMPPS's UNORD: either operand is a NaN.
    static void v128_unordered(ectx &e, MIR_reg_t d, MIR_reg_t a, MIR_reg_t b) {
        const auto t = v128_temp(e, "unordered"), ones = v128_temp(e, "unordered_ones");
        vop(e, MIR_VFCMEQ32, d, a, a);
        vop(e, MIR_VFCMEQ32, t, b, b);
        vop(e, MIR_VAND, d, d, t);
        vop(e, MIR_VCMEQ32, ones, t, t);
        vop(e, MIR_VXOR, d, d, ones);
    }

    static void v128_test(ectx &e, MIR_reg_t ok, MIR_reg_t gate, MIR_label_t rare,
                          bool low_lane = false) {
        if (ok == MIR_NON_VAR) {
            e.br(MIR_BNE, rare, e.r(gate), e.i(0));
            return;
        }
        const auto m = v128_int(e, "test");
        if (low_lane) {
            e.put(MIR_new_insn(e.mc, MIR_VEXT32, e.r(m), e.r(ok), e.i(0)));
            e.e3(MIR_XOR, e.r(m), e.r(m), e.i(0xffffffff));
        } else {
            vop(e, MIR_VUMINV32, m, ok);
            e.e3(MIR_XOR, e.r(m), e.r(m), e.i(0xffffffff));
        }
        if (gate != MIR_NON_VAR) e.e3(MIR_OR, e.r(m), e.r(m), e.r(gate));
        e.br(MIR_BNE, rare, e.r(m), e.i(0));
    }

    // SHUFPS x, x, 00/55/AA/FF, the broadcast of one register's lane, is two ZIPs of it with itself:
    // ZIP1 or ZIP2 doubles the low or high pair, the second picks the lane.
    static MIR_reg_t v128_shuffle(ectx &e, MIR_reg_t dst, MIR_reg_t src, u32 sel, const char *name) {
        const auto result = v128_temp(e, name);
        const u32 lane = sel & 3;
        if (dst == src && sel == lane * 0x55u) {
            const auto pair = v128_temp(e, name);
            vop(e, lane < 2 ? MIR_VZIP1_32 : MIR_VZIP2_32, pair, src, src);
            vop(e, lane & 1 ? MIR_VZIP2_32 : MIR_VZIP1_32, result, pair, pair);
        } else {
            e.put(MIR_new_insn(e.mc, MIR_VSHUF32, e.r(result), e.r(dst), e.r(src), e.i(sel)));
        }
        return result;
    }

    static MIR_reg_t v128_low_lane(ectx &e, MIR_reg_t dst, MIR_reg_t result) {
        const auto merged = v128_temp(e, "scalar");
        e.put(MIR_new_insn(e.mc, MIR_VINSV32, e.r(merged), e.r(dst), e.r(result), e.i(0)));
        return merged;
    }

    // ADDPS/ADDSS, MULPS/MULSS, SUBPS/SUBSS, DIVPS/DIVSS: a scalar form computes lane 0 alone and
    // keeps the destination's others.
    static MIR_insn_code_t v128_arith_code(u8 op, bool scalar) {
        switch (op) {
            case 0x58: return scalar ? MIR_VFADD32S : MIR_VFADD32;
            case 0x59: return scalar ? MIR_VFMUL32S : MIR_VFMUL32;
            case 0x5c: return scalar ? MIR_VFSUB32S : MIR_VFSUB32;
            default: return scalar ? MIR_VFDIV32S : MIR_VFDIV32;
        }
    }

    static bool emit_sse_v128(ectx &e, const cell_t &c) {
        if (!e.st->sse_v128 || c.opcode != 0x0F || !c.osize32 || c.rep == 0xf2 || c.has_lock)
            return false;
        const u8 op = c.opcode2;
        const u32 reg = (c.modrm >> 3) & 7, rm = c.modrm & 7;
        const bool scalar = c.rep == 0xf3, memory = !c.ea.is_reg;
        const bool host_fp = e.nb->snap_x87mode >= 1;
        bool handled = false;
        switch (op) {
            case 0x10: case 0x11: handled = true; break; // MOVUPS, MOVSS
            case 0x28: case 0x29: handled = !scalar; break; // MOVAPS
            case 0x2b: handled = !scalar && memory; break; // MOVNTPS
            case 0x12: case 0x16: handled = !scalar; break; // MOVLPS/MOVHLPS, MOVHPS/MOVLHPS
            case 0x13: case 0x17: handled = !scalar && memory; break; // MOVLPS, MOVHPS stores
            case 0x14: case 0x15: case 0xc6: handled = !scalar; break; // UNPCKLPS, UNPCKHPS, SHUFPS
            case 0x54: case 0x55: case 0x56: case 0x57: handled = !scalar; break; // logic
            case 0x50: handled = !scalar && !memory; break; // MOVMSKPS
            case 0x51: case 0x52: case 0x53: case 0x58: case 0x59:
            case 0x5c: case 0x5d: case 0x5e: case 0x5f: case 0xc2:
                handled = host_fp; break; // arithmetic, CMPPS/CMPSS
            default: break;
        }
        if (!handled) return false;
        e.st->v128_cells.fetch_add(1, std::memory_order_relaxed);
        const auto rare = e.lab(), done = e.lab();
        sse_gate(e, rare);
        switch (op) {
            case 0x10: case 0x28: { // MOVUPS/MOVAPS xmm, xmm/m128; MOVSS xmm, xmm/m32
                if (scalar && !memory) {
                    const auto src = xmm_read(e, rm), dst = xmm_read(e, reg);
                    xmm_write(e, reg, v128_low_lane(e, dst, src));
                } else if (memory) {
                    xmm_write(e, reg, v128_load(e, c, scalar ? 4 : 16, rare, op == 0x28));
                } else {
                    xmm_write(e, reg, xmm_read(e, rm));
                }
                break;
            }
            case 0x11: case 0x29: case 0x2b: { // MOVUPS/MOVAPS/MOVNTPS xmm/m128, xmm; MOVSS
                const auto src = xmm_read(e, reg);
                if (memory) {
                    v128_store(e, c, src, scalar ? 4 : 16, rare, op != 0x11);
                } else if (scalar) {
                    xmm_write(e, rm, v128_low_lane(e, xmm_read(e, rm), src));
                } else {
                    xmm_write(e, rm, src);
                }
                break;
            }
            case 0x12: case 0x16: { // MOVLPS/MOVHPS xmm, m64; MOVHLPS/MOVLHPS xmm, xmm
                const auto dst = xmm_read(e, reg);
                const auto half = v128_int(e, "half"), result = v128_temp(e, "half");
                if (memory) {
                    const auto address = v128_address(e, c);
                    mem_read(e, ea_seg(c), address, 8, half, SK_CACHED);
                } else {
                    vop(e, op == 0x12 ? MIR_VEXTHI64 : MIR_VEXTLO64, half, xmm_read(e, rm));
                }
                vop(e, op == 0x12 ? MIR_VINSLO64 : MIR_VINSHI64, result, dst, half);
                xmm_write(e, reg, result);
                break;
            }
            case 0x13: case 0x17: // MOVLPS/MOVHPS m64, xmm
                v128_store(e, c, xmm_read(e, reg), 8, rare, false, op == 0x17);
                break;
            case 0x50: { // MOVMSKPS r32, xmm
                const auto mask = v128_int(e, "movmskps");
                vop(e, MIR_VSIGNMASK32, mask, xmm_read(e, rm));
                e.set32(reg, mask);
                break;
            }
            default: {
                // Two-operand forms: XMMreg op= xmm/m128.
                if (op == 0x57 && !memory && rm == reg) { // XORPS x, x: the zero idiom
                    const auto zero = v128_temp(e, "zero");
                    vop(e, MIR_VZERO, zero);
                    xmm_write(e, reg, zero);
                    break;
                }
                const bool fast = e.sse_fast;
                const bool arithmetic = op == 0x51 || op == 0x58 || op == 0x59 || op == 0x5c || op == 0x5e;
                const bool ordering = op == 0x5d || op == 0x5f || op == 0xc2;
                MIR_reg_t gate = MIR_NON_VAR;
                if (arithmetic) gate = v128_gate(e, v128_arithmetic_needs(e));
                else if (ordering && fast) gate = v128_gate(e, V128_MASKED);
                const auto dst = xmm_read(e, reg);
                const auto src = memory ? v128_load(e, c, scalar ? 4 : 16, rare, !scalar) : xmm_read(e, rm);
                const auto zero = v128_temp(e, "zero"), ok = v128_temp(e, "ok");
                vop(e, MIR_VZERO, zero);
                vop(e, MIR_VCMEQ32, ok, zero, zero); // all-ones
                const auto result = v128_temp(e, "result");
                bool tested = false, controlled = false, merged = false;
                switch (op) {
                    case 0x14: vop(e, MIR_VZIP1_32, result, dst, src); break;
                    case 0x15: vop(e, MIR_VZIP2_32, result, dst, src); break;
                    case 0xc6: vop(e, MIR_VMOV, result, v128_shuffle(e, dst, src, c.immediate0 & 0xff, "shuf")); break;
                    case 0x54: vop(e, MIR_VAND, result, dst, src); break;
                    case 0x55: vop(e, MIR_VANDN, result, dst, src); break; // ~dst & src
                    case 0x56: vop(e, MIR_VOR, result, dst, src); break;
                    case 0x57: vop(e, MIR_VXOR, result, dst, src); break;
                    case 0x58: case 0x59: case 0x5c: case 0x5e: {
                        if (!fast) {
                            v128_input(e, ok, dst, zero);
                            v128_input(e, ok, src, zero);
                        }
                        vop(e, v128_arith_code(op, scalar), result, dst, src);
                        merged = scalar;
                        if (fast) {
                            v128_ordered(e, ok, result, scalar);
                        } else if (op == 0x59) { // a zero product only from a zero factor
                            const auto zero_ok = v128_zero_lanes(e, dst, zero);
                            vop(e, MIR_VOR, zero_ok, zero_ok, v128_zero_lanes(e, src, zero));
                            v128_result(e, ok, result, zero, V128_ZERO_MASK, zero_ok);
                        } else if (op == 0x5e) { // a zero quotient only from a zero dividend
                            v128_result(e, ok, result, zero, V128_ZERO_MASK, v128_zero_lanes(e, dst, zero));
                        } else {
                            v128_result(e, ok, result, zero, V128_ZERO_ANY);
                        }
                        tested = controlled = true;
                        break;
                    }
                    case 0x51: // SQRTPS: a negative operand gives a NaN
                        if (!fast) v128_input(e, ok, src, zero);
                        if (scalar) vop(e, MIR_VFSQRT32S, result, dst, src);
                        else vop(e, MIR_VFSQRT32, result, src);
                        merged = scalar;
                        if (fast) v128_ordered(e, ok, result, scalar);
                        else v128_result(e, ok, result, zero, V128_ZERO_ANY);
                        tested = controlled = true;
                        break;
                    case 0x52: case 0x53: { // RSQRTPS, RCPPS: no flags
                        v128_estimate(e, op, ok, result, src, scalar);
                        tested = controlled = true;
                        break;
                    }
                    case 0x5d: case 0x5f: { // MINPS, MAXPS: the second operand unless dst is strictly below/above
                        // x86's rule for NaNs and equal zeros too
                        if (!fast) {
                            v128_input(e, ok, dst, zero);
                            v128_input(e, ok, src, zero);
                        }
                        const auto mask = v128_temp(e, "minmax");
                        if (op == 0x5d) vop(e, MIR_VFCMGT32, mask, src, dst); // dst < src
                        else vop(e, MIR_VFCMGT32, mask, dst, src); // dst > src
                        e.put(MIR_new_insn(e.mc, MIR_VBSL, e.r(result), e.r(mask), e.r(dst), e.r(src)));
                        tested = true;
                        break;
                    }
                    default: { // CMPPS
                        if (!fast) {
                            v128_input(e, ok, dst, zero);
                            v128_input(e, ok, src, zero);
                        }
                        const u32 predicate = c.immediate0 & 7;
                        switch (predicate & 3) {
                            case 0: vop(e, MIR_VFCMEQ32, result, dst, src); break;
                            case 1: vop(e, MIR_VFCMGT32, result, src, dst); break; // dst < src
                            case 2: vop(e, MIR_VFCMGE32, result, src, dst); break; // dst <= src
                            default:
                                if (fast) v128_unordered(e, result, dst, src);
                                else vop(e, MIR_VZERO, result);
                                break;
                        }
                        if (predicate & 4) { // NEQ, NLT, NLE, ORD: the complement
                            const auto ones = v128_temp(e, "ones");
                            vop(e, MIR_VCMEQ32, ones, zero, zero);
                            vop(e, MIR_VXOR, result, result, ones);
                        }
                        tested = true;
                        break;
                    }
                }
                const auto written = scalar && !merged ? v128_low_lane(e, dst, result) : result;
                if (!tested) {
                    xmm_write(e, reg, written);
                    break;
                }
                if (controlled && !sse_exact_cell(e, e.k)) {
                    const auto cold = e.lab();
                    v128_test(e, ok, gate, cold, scalar);
                    xmm_write(e, reg, written);
                    e.jmp(done);
                    e.place(cold);
                    sse_cold_exit(e, e.nb, e.k);
                    break;
                }
                if (!controlled) {
                    v128_test(e, fast ? MIR_NON_VAR : ok, gate, rare, scalar);
                    xmm_write(e, reg, written);
                    break;
                }
                const auto lanewise = e.lab();
                xmm_homes(e);
                ectx at_test = e;
                at_test.cfg_trampolines.clear();
                v128_test(e, ok, gate, lanewise, scalar);
                xmm_write(e, reg, written);
                e.jmp(done);
                e.place(lanewise);
                emit_sse_fp(at_test, c);
                at_test.emit_cfg_owner_conversion(at_test.current_cfg_owner(), e.current_cfg_owner());
                at_test.adopt_cfg_owner(e.current_cfg_owner());
                if (!at_test.cfg_trampolines.empty()) {
                    const auto rejoin = at_test.lab();
                    at_test.jmp(rejoin);
                    at_test.flush_cfg_trampolines();
                    at_test.place(rejoin);
                }
                e.req |= at_test.req;
                e.xmm_join(at_test);
                break;
            }
        }
        e.jmp(done);
        e.place(rare);
        emit_indexed_ci_bail(e, e.nb, e.k);
        e.place(done);
        return true;
    }

    static bool sse_run_cell(const ectx &e, u32 k) {
        const cell_t &c = e.nb->cells[k];
        if (classify(c) != XNF_SSE || c.opcode != 0x0F || !c.osize32 || c.has_lock ||
            (c.rep && c.rep != 0xf3) || (c.prefix_cycles & C::decoded_cell_shadow_successor))
            return false;
        const bool scalar = c.rep == 0xf3, memory = !c.ea.is_reg;
        if (memory && checked_write_cell(e.nb->checked_memory_cells, e.nb->ci_cell(k))) return false;
        switch (c.opcode2) {
            case 0x10: return true; // MOVUPS, MOVSS: loads, moves
            case 0x11: return !memory;
            case 0x28: return !scalar; // MOVAPS
            case 0x29: return !scalar && !memory;
            case 0x12: case 0x16: case 0x14: case 0x15: case 0xc6:
            case 0x54: case 0x55: case 0x56: case 0x57: return !scalar;
            case 0x51: case 0x52: case 0x53: case 0x58: case 0x59:
            case 0x5c: case 0x5d: case 0x5e: case 0x5f: case 0xc2: return true;
            default: return false;
        }
    }

    static bool sse_run_tested(const cell_t &c) {
        const u8 op = c.opcode2;
        return op == 0x51 || op == 0x52 || op == 0x53 || op == 0x58 || op == 0x59 || op == 0x5c ||
               op == 0x5d || op == 0x5e || op == 0x5f || op == 0xc2;
    }

    static bool emit_sse_run(ectx &e, native_block *nb) {
        if (!e.st->sse_v128 || !e.st->sse_runs_enabled || nb->snap_x87mode < 1 ||
            nb->checked_memory || nb->checked_write_all)
            return false;
        const u32 first = e.k;
        u32 end = first, tested = 0;
        const auto inside = [&](u32 k) {
            return k == first || !nb->region || nb->region->sites[k].local_retired;
        };
        while (end + 1 < e.ncells && inside(end) && sse_run_cell(e, end))
            tested += sse_run_tested(nb->cells[end++]);
        if (end - first < 2 || tested < 2) return false;
        u32 from = first;
        while (from > 0 && (!nb->region || nb->region->sites[from].local_retired) && sse_run_cell(e, from - 1))
            --from;
        for (u32 k = from; k < end; ++k)
            if (sse_promoted_cell(e, k)) return false;
        e.st->sse_runs.fetch_add(1, std::memory_order_relaxed);
        e.st->sse_run_cells.fetch_add(end - first, std::memory_order_relaxed);
        const auto slow = e.lab(), join = e.lab(), undefined = e.lab();
        if (e.nzcv_pending) e.commit_deferred_nzcv(ectx::NZR_RAW_FAULT);
        // CR4.OSFXSR first: #UD outranks the operands' faults.
        const bool cr4_test = !e.sse_cr4_checked;
        ectx at_entry = e;
        at_entry.cfg_trampolines.clear();
        sse_gate(e, undefined);
        const bool fast = e.sse_fast;
        bool arithmetic = false, ordering = false;
        for (u32 k = first; k < end; ++k) {
            const u8 op = nb->cells[k].opcode2;
            arithmetic |= op == 0x51 || op == 0x58 || op == 0x59 || op == 0x5c || op == 0x5e;
            ordering |= op == 0x5d || op == 0x5f || op == 0xc2;
        }
        MIR_reg_t gate = MIR_NON_VAR;
        const auto require = [&](u32 needs) {
            const auto g = v128_gate(e, needs);
            if (gate == MIR_NON_VAR) gate = g;
            else {
                const auto both = v128_int(e, "run_gates");
                e.e3(MIR_OR, e.r(both), e.r(gate), e.r(g));
                gate = both;
            }
        };
        if (arithmetic) require(v128_arithmetic_needs(e));
        if (ordering && fast && !arithmetic) require(V128_MASKED);
        std::vector<MIR_reg_t> address(end - first, MIR_NON_VAR), loaded(end - first, MIR_NON_VAR);
        for (u32 k = first; k < end; ++k)
            if (!nb->cells[k].ea.is_reg) address[k - first] = v128_address(e, nb->cells[k]);
        xmm_homes(e);
        ectx per_cell = e;
        per_cell.cfg_trampolines.clear();
        const auto aligned = [&](const cell_t &c) {
            return c.rep != 0xf3 && c.opcode2 != 0x10 && c.opcode2 != 0x12 && c.opcode2 != 0x16;
        };
        for (u32 k = first; k < end; ++k)
            if (!nb->cells[k].ea.is_reg && aligned(nb->cells[k]))
                sse_alignment(e, nb->cells[k], address[k - first], 15, slow);
        for (u32 k = first; k < end; ++k) {
            const cell_t &c = nb->cells[k];
            if (c.ea.is_reg) continue;
            if (c.opcode2 == 0x12 || c.opcode2 == 0x16) {
                loaded[k - first] = v128_int(e, "run_half");
                mem_read(e, ea_seg(c), address[k - first], 8, loaded[k - first], SK_CACHED);
            } else {
                loaded[k - first] = v128_read(e, c, address[k - first], c.rep == 0xf3 ? 4 : 16);
            }
        }
        MIR_reg_t value[8]{};
        u8 known[8]{};
        bool written[8]{};
        const auto read = [&](u32 r) {
            if (!value[r]) value[r] = xmm_read(e, r);
            return value[r];
        };
        const auto zero = v128_temp(e, "run_zero"), ones = v128_temp(e, "run_ones");
        const auto ok = v128_temp(e, "run_ok");
        vop(e, MIR_VZERO, zero);
        vop(e, MIR_VCMEQ32, ones, zero, zero);
        vop(e, MIR_VMOV, ok, ones);
        MIR_reg_t high = MIR_NON_VAR;
        const auto test = [&](bool scalar) {
            if (!scalar) return ok;
            const auto t = v128_temp(e, "run_test");
            vop(e, MIR_VMOV, t, ones);
            return t;
        };
        const auto fold = [&](MIR_reg_t t) {
            if (t == ok) return;
            if (high == MIR_NON_VAR) {
                high = v128_temp(e, "run_high");
                const auto bits = v128_int(e, "run_high_bits");
                e.e2(MIR_MOV, e.r(bits), e.i(0));
                e.put(MIR_new_insn(e.mc, MIR_VINS32, e.r(high), e.r(ones), e.r(bits), e.i(0)));
            }
            vop(e, MIR_VOR, t, t, high);
            vop(e, MIR_VAND, ok, ok, t);
        };
        const auto set = [&](u32 r, MIR_reg_t v, u32 lanes) {
            value[r] = v;
            known[r] = static_cast<u8>(lanes & 0xf);
            written[r] = true;
        };
        const auto pick = [](u32 lanes, u32 n) { return (lanes >> n) & 1u; };
        for (u32 k = first; k < end; ++k) {
            e.k = k;
            const cell_t &c = nb->cells[k];
            const u8 op = c.opcode2;
            const u32 reg = (c.modrm >> 3) & 7, rm = c.modrm & 7;
            const bool scalar = c.rep == 0xf3, memory = !c.ea.is_reg;
            const MIR_reg_t mem = loaded[k - first];
            e.st->v128_cells.fetch_add(1, std::memory_order_relaxed);
            // a memory operand's lanes are unknown, but for MOVSS's zeroed upper lanes.
            const auto source = [&]() { return memory ? mem : read(rm); };
            const u32 source_known = memory ? 0u : known[rm];
            const auto need = [&](u32 lanes) { return scalar ? !(lanes & 1u) : lanes != 0xfu; };
            const auto merged = [&](MIR_reg_t dst, MIR_reg_t result) {
                return scalar ? v128_low_lane(e, dst, result) : result;
            };
            switch (op) {
                case 0x10: case 0x28: // MOVUPS/MOVAPS xmm, xmm/m128; MOVSS xmm, xmm/m32
                    if (memory) set(reg, mem, scalar ? 0xeu : 0u);
                    else if (scalar)
                        set(reg, merged(read(reg), read(rm)), (known[reg] & 0xeu) | (known[rm] & 1u));
                    else set(reg, read(rm), known[rm]);
                    break;
                case 0x11: case 0x29: // their register forms: XMMrm = XMMreg
                    if (scalar)
                        set(rm, merged(read(rm), read(reg)), (known[rm] & 0xeu) | (known[reg] & 1u));
                    else set(rm, read(reg), known[reg]);
                    break;
                case 0x12: case 0x16: { // MOVLPS/MOVHPS xmm, m64; MOVHLPS/MOVLHPS xmm, xmm
                    const auto dst = read(reg);
                    MIR_reg_t half = mem;
                    if (!memory) {
                        half = v128_int(e, "run_half");
                        vop(e, op == 0x12 ? MIR_VEXTHI64 : MIR_VEXTLO64, half, read(rm));
                    }
                    const auto result = v128_temp(e, "run_half");
                    vop(e, op == 0x12 ? MIR_VINSLO64 : MIR_VINSHI64, result, dst, half);
                    const u32 moved = memory ? 0u : op == 0x12 ? (known[rm] >> 2) & 3u : known[rm] & 3u;
                    set(reg, result, op == 0x12 ? (known[reg] & 0xcu) | moved : (known[reg] & 3u) | (moved << 2));
                    break;
                }
                case 0x14: case 0x15: { // UNPCKLPS, UNPCKHPS
                    const auto dst = read(reg), src = source();
                    const u32 d = known[reg], sk = source_known, base = op == 0x14 ? 0u : 2u;
                    const auto result = v128_temp(e, "run_unpack");
                    vop(e, op == 0x14 ? MIR_VZIP1_32 : MIR_VZIP2_32, result, dst, src);
                    set(reg, result, pick(d, base) | pick(sk, base) << 1 | pick(d, base + 1) << 2 |
                                     pick(sk, base + 1) << 3);
                    break;
                }
                case 0xc6: { // SHUFPS
                    const auto dst = read(reg), src = source();
                    const u32 sel = c.immediate0 & 0xff;
                    const auto result = v128_shuffle(e, dst, src, sel, "run_shuf");
                    set(reg, result, pick(known[reg], sel & 3) | pick(known[reg], (sel >> 2) & 3) << 1 |
                                     pick(source_known, (sel >> 4) & 3) << 2 |
                                     pick(source_known, (sel >> 6) & 3) << 3);
                    break;
                }
                case 0x54: case 0x55: case 0x56: case 0x57: { // ANDPS, ANDNPS, ORPS, XORPS
                    if (op == 0x57 && !memory && rm == reg) { // the zero idiom
                        const auto z = v128_temp(e, "run_xor0");
                        vop(e, MIR_VZERO, z);
                        set(reg, z, 0xfu);
                        break;
                    }
                    const auto dst = read(reg), src = source();
                    const auto result = v128_temp(e, "run_logic");
                    vop(e, op == 0x54 ? MIR_VAND : op == 0x55 ? MIR_VANDN : op == 0x56                      ? MIR_VOR : MIR_VXOR,
                        result, dst, src);
                    set(reg, result, 0u);
                    break;
                }
                case 0x58: case 0x59: case 0x5c: case 0x5e: { // ADD, MUL, SUB, DIV (PS and SS)
                    const auto dst = read(reg), src = source();
                    const auto t = test(scalar);
                    if (!fast && need(known[reg])) v128_input(e, t, dst, zero);
                    if (!fast && need(source_known)) v128_input(e, t, src, zero);
                    const auto result = v128_temp(e, "run_arith");
                    vop(e, v128_arith_code(op, scalar), result, dst, src);
                    if (fast) {
                        v128_ordered(e, t, result, scalar);
                    } else if (op == 0x59) { // a zero product only from a zero factor
                        const auto zero_ok = v128_zero_lanes(e, dst, zero);
                        vop(e, MIR_VOR, zero_ok, zero_ok, v128_zero_lanes(e, src, zero));
                        v128_result(e, t, result, zero, V128_ZERO_MASK, zero_ok);
                    } else if (op == 0x5e) { // a zero quotient only from a zero dividend
                        v128_result(e, t, result, zero, V128_ZERO_MASK, v128_zero_lanes(e, dst, zero));
                    } else {
                        v128_result(e, t, result, zero, V128_ZERO_ANY);
                    }
                    fold(t);
                    set(reg, result, scalar ? (known[reg] & 0xeu) | 1u : 0xfu);
                    break;
                }
                case 0x51: case 0x52: case 0x53: { // SQRT, RSQRT, RCP (PS and SS)
                    const auto dst = read(reg), src = source();
                    const auto t = test(scalar);
                    if (!fast && op == 0x51 && need(source_known)) v128_input(e, t, src, zero);
                    const auto result = v128_temp(e, "run_unary");
                    if (op == 0x51) {
                        if (scalar) vop(e, MIR_VFSQRT32S, result, dst, src);
                        else vop(e, MIR_VFSQRT32, result, src);
                        if (fast) v128_ordered(e, t, result, scalar);
                        else v128_result(e, t, result, zero, V128_ZERO_ANY);
                    } else { // no flags
                        v128_estimate(e, op, t, result, src, scalar);
                    }
                    fold(t);
                    set(reg, op == 0x51 ? result : merged(dst, result), scalar ? (known[reg] & 0xeu) | 1u : 0xfu);
                    break;
                }
                case 0x5d: case 0x5f: { // MIN, MAX: the second operand unless dst is strictly below/above
                    const auto dst = read(reg), src = source();
                    if (!fast) {
                        const auto t = test(scalar);
                        if (need(known[reg])) v128_input(e, t, dst, zero);
                        if (need(source_known)) v128_input(e, t, src, zero);
                        fold(t);
                    }
                    const auto mask = v128_temp(e, "run_minmax"), result = v128_temp(e, "run_minmax");
                    if (op == 0x5d) vop(e, MIR_VFCMGT32, mask, src, dst);
                    else vop(e, MIR_VFCMGT32, mask, dst, src);
                    e.put(MIR_new_insn(e.mc, MIR_VBSL, e.r(result), e.r(mask), e.r(dst), e.r(src)));
                    set(reg, merged(dst, result), scalar ? (known[reg] & 0xeu) | 1u : 0xfu);
                    break;
                }
                default: { // CMPPS/CMPSS
                    const auto dst = read(reg), src = source();
                    if (!fast) {
                        const auto t = test(scalar);
                        if (need(known[reg])) v128_input(e, t, dst, zero);
                        if (need(source_known)) v128_input(e, t, src, zero);
                        fold(t);
                    }
                    const auto result = v128_temp(e, "run_cmp");
                    const u32 predicate = c.immediate0 & 7;
                    switch (predicate & 3) {
                        case 0: vop(e, MIR_VFCMEQ32, result, dst, src); break;
                        case 1: vop(e, MIR_VFCMGT32, result, src, dst); break; // dst < src
                        case 2: vop(e, MIR_VFCMGE32, result, src, dst); break; // dst <= src
                        default:
                            if (fast) v128_unordered(e, result, dst, src);
                            else vop(e, MIR_VZERO, result);
                            break;
                    }
                    if (predicate & 4) vop(e, MIR_VXOR, result, result, ones);
                    set(reg, merged(dst, result), scalar ? known[reg] & 0xeu : 0u);
                    break;
                }
            }
        }
        v128_test(e, ok, gate, slow);
        for (u32 r = 0; r < 8; ++r) {
            if (!written[r]) continue;
            for (u32 q = 0; q < 8; ++q)
                if (q != r && written[q] && value[r] == e.xmm_v[q]) {
                    const auto copy = v128_temp(e, "run_parallel");
                    vop(e, MIR_VMOV, copy, value[r]);
                    value[r] = copy;
                    break;
                }
        }
        for (u32 r = 0; r < 8; ++r)
            if (written[r]) xmm_write(e, r, value[r]);
        e.jmp(join);
        e.place(slow);
        {
            const auto counter = v128_int(e, "run_fallbacks"), n = v128_int(e, "run_fallbacks_n");
            e.e2(MIR_MOV, e.r(counter), e.i(reinterpret_cast<i64>(&e.st->sse_run_fallbacks)));
            e.e2(MIR_MOV, e.r(n), e.m(MIR_T_I64, 0, counter));
            e.e3(MIR_ADD, e.r(n), e.r(n), e.i(1));
            e.e2(MIR_MOV, e.m(MIR_T_I64, 0, counter), e.r(n));
        }
        sse_cold_exit(per_cell, nb, first);
        per_cell.flush_cfg_trampolines();
        e.req |= per_cell.req;
        if (cr4_test) {
            e.place(undefined);
            emit_indexed_ci_bail(at_entry, nb, first);
            at_entry.flush_cfg_trampolines();
            e.req |= at_entry.req;
        }
        e.place(join);
        e.k = end - 1;
        return true;
    }
#endif
