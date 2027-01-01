// The floating-point instructions, the direct tier's semantics (ppc_jit.cpp emit_fp, after
// ppc_fpu.cpp): no FPSCR status bits are computed in either tier; the host runs in FPSCR[RN]'s
// mode (engine::enter). The FPRs are double variables; a single result is rounded to single and
// back.
front::result front::emit_fp(u32 op, std::string_view name, u32 index) {
    const u32 ft = f_rd(op), fa = f_ra(op), fb = f_rb(op), fc = (op >> 6) & 31;
    const u32 ra = f_ra(op), rb = f_rb(op);
    const auto single_round = [&](MIR_reg_t d) { return dop2(MIR_F2D, R(op2f(MIR_D2F, R(d)))); };
    // mffs: the FPSCR into FRT's low word, its upper word 0.
    if (name == "mffs") {
        uses_fp = true;
        fwr(ft, R(dop2(MIR_I2DB, R(ld(MIR_T_U32, L.fpscr, cpu)))));
        fp_record(op);
        return result::done;
    }
    // mtfsf: FPSCR's fields FLM selects from FRB's low word, then VX and FEX summarised. An enable
    // set: out before it, for the interpreter. RN or NI changed: on past it to the loop (exit_mode),
    // whose next chain takes the context the new modes want.
    if (name == "mtfsf") {
        if (!L.exit_mode || ((op >> 25) & 1) || ((op >> 16) & 1)) return result::end_before;
        const u32 flm = (op >> 17) & 0xff;
        u32 mask = 0;
        for (u32 i = 0; i < 8; ++i)
            if ((flm >> (7 - i)) & 1) mask |= 0xfu << (4 * (7 - i));
        uses_fp = true;
        constexpr u32 VX = 1u << 29, FEX = 1u << 30, VX_ALL = 0x01f80700u, ENABLES = 0xf8u;
        const MIR_reg_t old = ld(MIR_T_U32, L.fpscr, cpu);
        const MIR_reg_t low = zext32(R(op2(MIR_D2IB, R(fr[fb]))));
        MIR_reg_t v = op3(MIR_OR, R(op3(MIR_AND, R(old), KU(~mask & 0xffffffffu))), R(op3(MIR_AND, R(low), KU(mask))));
        v = op3(MIR_AND, R(v), KU(~(VX | FEX) & 0xffffffffu));
        v = op3(MIR_OR, R(v), R(op3(MIR_LSH, R(op3(MIR_NE, R(op3(MIR_AND, R(v), KU(VX_ALL))), K(0))), K(29))));
        const MIR_reg_t over = op3(MIR_AND, R(op3(MIR_URSH, R(v), K(22))), R(v));
        v = op3(MIR_OR, R(v), R(op3(MIR_LSH, R(op3(MIR_NE, R(op3(MIR_AND, R(over), KU(ENABLES))), K(0))), K(30))));
        const MIR_label_t plain = label();
        br3(MIR_BEQ, plain, R(op3(MIR_AND, R(v), KU(ENABLES))), K(0));
        write_back();
        refund(index);
        leave_with(L.exit_interp, cia);
        bind(plain);
        st(MIR_T_U32, L.fpscr, cpu, R(v));
        fp_record(op);
        const MIR_label_t same = label();
        br3(MIR_BEQ, same, R(op3(MIR_AND, R(op3(MIR_XOR, R(old), R(v))), K(7))), K(0));
        write_back();
        refund(index + 1);
        leave_with(L.exit_mode, sf ? cia + 4 : ((cia + 4) & 0xffffffffull));
        bind(same);
        return result::done;
    }
    // Loads and stores: single (converted as the host converts) or double (the bits as they are).
    const bool lf = name.starts_with("lf"), stf = name.starts_with("stf");
    if ((lf || stf) && name != "stfiwx") {
        const std::string_view rest = name.substr(lf ? 2 : 3); // s|d, then u, x, ux
        if (rest.empty() || (rest[0] != 's' && rest[0] != 'd')) return result::end_before;
        const bool single = rest[0] == 's', update = rest.find('u') != std::string_view::npos,
                   indexed = rest.find('x') != std::string_view::npos;
        uses_fp = true;
        const bool zero = !update && ra == 0;
        MIR_reg_t ea;
        if (indexed) ea = zero ? op2(MIR_MOV, R(g[rb])) : op3(MIR_ADD, R(g[ra]), R(g[rb]));
        else ea = zero ? op2(MIR_MOV, K(f_simm(op))) : op3(MIR_ADD, R(g[ra]), K(f_simm(op)));
        const MIR_reg_t off = window_offset(ea);
        const MIR_type_t type = single ? MIR_T_U32 : MIR_T_I64;
        if (stf) {
            // The value made before the site (see site()).
            const MIR_reg_t bits = single ? op2(MIR_F2IB, R(op2f(MIR_D2F, R(fr[ft])))) : op2(MIR_D2IB, R(fr[ft]));
            const MIR_reg_t v = op2(single ? MIR_BSWAP32 : MIR_BSWAP64, R(bits));
            const u32 id = site(index);
            I2(MIR_MOV, marked(MIR_new_mem_op(ctx, type, 0, win, off, 1), id), R(v));
            keep_alive(id);
        } else {
            const u32 id = site(index);
            const MIR_reg_t raw = op2(MIR_MOV, marked(MIR_new_mem_op(ctx, type, 0, win, off, 1), id));
            keep_alive(id);
            const MIR_reg_t bits = op2(single ? MIR_BSWAP32 : MIR_BSWAP64, R(raw));
            fwr(ft, single ? R(dop2(MIR_F2D, R(op2f(MIR_I2FB, R(bits))))) : R(dop2(MIR_I2DB, R(bits))));
        }
        if (update) wr(ra, R(ea));
        return result::done;
    }
    // stfiwx: FRS's low word, as it is, at (rA|0) + rB.
    if (name == "stfiwx") {
        uses_fp = true;
        const MIR_reg_t ea = ra == 0 ? op2(MIR_MOV, R(g[rb])) : op3(MIR_ADD, R(g[ra]), R(g[rb]));
        const MIR_reg_t off = window_offset(ea);
        const MIR_reg_t v = op2(MIR_BSWAP32, R(op2(MIR_D2IB, R(fr[ft]))));
        const u32 id = site(index);
        I2(MIR_MOV, marked(MIR_new_mem_op(ctx, MIR_T_U32, 0, win, off, 1), id), R(v));
        keep_alive(id);
        return result::done;
    }
    // Moves: the sign bit alone (on the bits: exact for NaNs too).
    if (name == "fmr" || name == "fneg" || name == "fabs" || name == "fnabs") {
        uses_fp = true;
        constexpr u64 SIGN = 1ull << 63;
        MIR_reg_t x = op2(MIR_D2IB, R(fr[fb]));
        if (name == "fneg") x = op3(MIR_XOR, R(x), KU(SIGN));
        else if (name == "fabs") x = op3(MIR_AND, R(x), KU(~SIGN));
        else if (name == "fnabs") x = op3(MIR_OR, R(x), KU(SIGN));
        fwr(ft, R(dop2(MIR_I2DB, R(x))));
        fp_record(op);
        return result::done;
    }
    // fsel: FRA >= 0 (a NaN is not; -0 is) picks FRC, else FRB.
    if (name == "fsel") {
        uses_fp = true;
        const MIR_reg_t res = dop2(MIR_DMOV, R(fr[fb]));
        const MIR_label_t pick_c = label(), done = label();
        br3(MIR_DBGE, pick_c, R(fr[fa]), KD(0.0));
        jmp(done);
        bind(pick_c);
        I2(MIR_DMOV, R(res), R(fr[fc]));
        bind(done);
        fwr(ft, R(res));
        fp_record(op);
        return result::done;
    }
    // Arithmetic: the host's double result, a single one rounded to single after, a negative
    // multiply-add's rounded result negated unless a NaN.
    {
        enum kind { none, ADD, SUB, MUL, DIV, SQRT, MADD, MSUB, RES, RSQRTE };
        struct row { std::string_view name; kind k; bool single, negate; };
        static constexpr row rows[] = {
            {"fadd", ADD, false, false}, {"fadds", ADD, true, false}, {"fsub", SUB, false, false}, {"fsubs", SUB, true, false},
            {"fmul", MUL, false, false}, {"fmuls", MUL, true, false}, {"fdiv", DIV, false, false}, {"fdivs", DIV, true, false},
            {"fsqrt", SQRT, false, false}, {"fsqrts", SQRT, true, false}, {"fres", RES, true, false},
            {"frsqrte", RSQRTE, false, false}, {"fmadd", MADD, false, false}, {"fmadds", MADD, true, false},
            {"fmsub", MSUB, false, false}, {"fmsubs", MSUB, true, false}, {"fnmadd", MADD, false, true},
            {"fnmadds", MADD, true, true}, {"fnmsub", MSUB, false, true}, {"fnmsubs", MSUB, true, true},
        };
        // The decoder's names carry no '.' (Rc is the op's bit 0).
        const row *r = nullptr;
        for (const row &x : rows)
            if (x.name == name) r = &x;
        // The fused forms on x86-64 need FMA3 (Haswell, Piledriver on): without it, the interpreter's.
        if (r && X86_HOST && (r->k == MADD || r->k == MSUB) && !host_has_fma()) return result::end_before;
        if (r) {
            uses_fp = true;
            const MIR_op_t a = R(fr[fa]), b = R(fr[fb]), c = R(fr[fc]);
            MIR_reg_t v;
            switch (r->k) {
                case ADD: v = dop3(MIR_DADD, a, b); break;
                case SUB: v = dop3(MIR_DSUB, a, b); break;
                case MUL: v = dop3(MIR_DMUL, a, c); break;
                case DIV: v = dop3(MIR_DDIV, a, b); break;
                case SQRT: v = dop2(MIR_DSQRT, b); break;
                case MADD: v = DT(), put(MIR_new_insn(ctx, MIR_DFMA, R(v), a, c, b)); break;  // a * c + b
                case MSUB: v = DT(), put(MIR_new_insn(ctx, MIR_DFNMS, R(v), a, c, b)); break; // a * c - b
                case RES: v = dop3(MIR_DDIV, KD(1.0), b); break;
                case RSQRTE: v = dop3(MIR_DDIV, KD(1.0), R(dop2(MIR_DSQRT, b))); break;
                default: return result::end_before;
            }
            if (r->single) v = single_round(v);
            if (r->negate) {
                const MIR_label_t nan = label();
                br3(MIR_DBNE, nan, R(v), R(v));
                I2(MIR_DNEG, R(v), R(v));
                bind(nan);
            }
            fwr(ft, R(v));
            fp_record(op);
            return result::done;
        }
    }
    if (name == "frsp") {
        uses_fp = true;
        fwr(ft, R(single_round(fr[fb])));
        fp_record(op);
        return result::done;
    }
    if (name == "fcfid") {
        uses_fp = true;
        fwr(ft, R(dop2(MIR_I2D, R(op2(MIR_D2IB, R(fr[fb]))))));
        fp_record(op);
        return result::done;
    }
    // To integer: saturating, a NaN 0x80000000 (word, nothing above) or the sign bit (doubleword);
    // a word result's upper word its sign extension. fctiw/fctid round in FPSCR[RN]'s mode (the
    // host's in the chain), the z forms toward zero.
    if (name == "fctiw" || name == "fctiwz" || name == "fctid" || name == "fctidz") {
        uses_fp = true;
        const bool word = name[4] == 'w', zero = name.back() == 'z';
        const MIR_reg_t v = zero ? fr[fb] : dop2(MIR_DRINTI, R(fr[fb]));
        const MIR_reg_t x = op2(MIR_D2I, R(v)); // fcvtzs: saturating, a NaN 0
        if (X86_HOST) {
            // cvttsd2si: 2^63 and above INT64_MIN, not saturated.
            const MIR_label_t in_range = label();
            br3(MIR_DBLT, in_range, R(v), KD(9223372036854775808.0));
            I2(MIR_MOV, R(x), K(INT64_MAX));
            bind(in_range);
        }
        if (word) {
            const MIR_label_t low_ok = label(), high_ok = label();
            br3(MIR_BGE, low_ok, R(x), K(INT32_MIN));
            I2(MIR_MOV, R(x), K(INT32_MIN));
            bind(low_ok);
            br3(MIR_BLE, high_ok, R(x), K(INT32_MAX));
            I2(MIR_MOV, R(x), K(INT32_MAX));
            bind(high_ok);
        }
        const MIR_label_t number = label();
        br3(MIR_DBEQ, number, R(v), R(v));
        I2(MIR_MOV, R(x), KU(word ? 0x80000000ull : 0x8000000000000000ull));
        bind(number);
        fwr(ft, R(dop2(MIR_I2DB, R(x))));
        fp_record(op);
        return result::done;
    }
    // Compares: CR field BF and FPSCR[FPCC] (8 less, 4 greater, 2 equal, 1 unordered).
    if (name == "fcmpu" || name == "fcmpo") {
        uses_fp = true;
        const u32 field = (op >> 23) & 7;
        const MIR_op_t a = R(fr[fa]), b = R(fr[fb]);
        const MIR_reg_t lt = op3(MIR_DLT, a, b), gt = op3(MIR_DGT, a, b), eq = op3(MIR_DEQ, a, b);
        const MIR_reg_t ordered = op3(MIR_OR, R(op3(MIR_OR, R(lt), R(gt))), R(eq));
        MIR_reg_t v = op3(MIR_OR, R(op3(MIR_LSH, R(lt), K(3))), R(op3(MIR_LSH, R(gt), K(2))));
        v = op3(MIR_OR, R(v), R(op3(MIR_LSH, R(eq), K(1))));
        v = op3(MIR_OR, R(v), R(op3(MIR_XOR, R(ordered), K(1))));
        st(MIR_T_U8, L.crf + field, cpu, R(v));
        cmp[field].valid = false;
        const MIR_reg_t fpscr = op3(MIR_AND, R(ld(MIR_T_U32, L.fpscr, cpu)), KU(~0xf000u & 0xffffffffu));
        st(MIR_T_U32, L.fpscr, cpu, R(op3(MIR_OR, R(fpscr), R(op3(MIR_LSH, R(v), K(12))))));
        return result::done;
    }
    return result::end_before;
}
