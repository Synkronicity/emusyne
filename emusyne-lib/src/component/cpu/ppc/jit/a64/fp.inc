compiler::result compiler::emit_fp(u32 op, std::string_view name, op_id id, u32 index) {
    const u32 ft = f_rd(op), fa = f_ra(op), fb = f_rb(op), fc = (op >> 6) & 31;
    const u32 ra = f_ra(op), rb = f_rb(op);
    // mffs: the FPSCR into FRT's low word, its upper word 0 (no status bit is computed in either
    // tier, so the FPSCR is as stored); CR1 for the record form.
    if (id == op_id::mffs) {
        uses_fp = true;
        a.ldr_off(T0, CPU, L.fpscr, 4);
        a.fmov_d_x(0, T0);
        fst(0, ft);
        fp_record(op);
        return result::done;
    }
    // mtfsf (op_mtfsf): FPSCR's fields FLM selects from FRB's low word, then VX and FEX summarised.
    // An enable set: out before it, for the interpreter (which reports it). RN or NI changed: on
    // past it to the loop (exit mode), whose next chain takes the context the new modes want.
    if (id == op_id::mtfsf && L.exit_mode) {
        if (((op >> 25) & 1) || ((op >> 16) & 1)) return result::end_before;
        const u32 flm = (op >> 17) & 0xff;
        u32 mask = 0;
        for (u32 i = 0; i < 8; ++i)
            if ((flm >> (7 - i)) & 1) mask |= 0xfu << (4 * (7 - i));
        uses_fp = true;
        constexpr u32 VX = 1u << 29, FEX = 1u << 30, VX_ALL = 0x01f80700u, ENABLES = 0xf8u;
        a.ldr_off(T0, CPU, L.fpscr, 4);  // the old
        fld(0, fb);
        a.fmov_w_s(T1, 0);                // FRB's low word
        a.mov_imm(T2, mask);
        a.bic(T3, T0, T2, false);
        a.and_(T1, T1, T2, false);
        a.orr(T3, T3, T1, false);         // the new, before its summary
        a.mov_imm(T2, ~(VX | FEX));
        a.and_(T3, T3, T2, false);
        a.mov_imm(T2, VX_ALL);
        a.tst(T3, T2, false);
        a.cset(T1, NE, false);
        a.orr(T3, T3, T1, false, 0, 29);  // VX
        a.lsr_imm(T1, T3, 22, false);     // exception bits (VX OX UX ZX XX at 29-25) over their enables (7-3)
        a.and_(T1, T1, T3, false);
        a.tst_imm(T1, ENABLES, false);
        a.cset(T1, NE, false);
        a.orr(T3, T3, T1, false, 0, 30);  // FEX
        a.tst_imm(T3, ENABLES, false);
        const u32 plain = a.b_cond(EQ);
        write_back();
        refund(index - 1); // this instruction and everything after it
        store_pc(T0, sf ? cia_now : (cia_now & 0xffffffffull));
        a.mov_imm(T0, L.exit_interp);
        a.str_off(T0, RS, L.rs_exit, 1);
        leave();
        a.bind(plain, a.pos());
        a.str_off(T3, CPU, L.fpscr, 4);
        fp_record(op);
        a.eor(T0, T0, T3, false);
        a.tst_imm(T0, 7, false);
        const u32 same = a.b_cond(EQ);
        write_back();
        refund(index); // everything after it
        if (const u64 after = sf ? cia_now + 4 : ((cia_now + 4) & 0xffffffffull); native_modes() && L.th_rounding && !(keyed && after >> 31)) {
            // On through a64_mode_stub, which chooses the run state again (NI) and sets the host's FPCR (RN).
            a.ldr_off(T0, CPU, L.msr, 8);
            full_pc(T1, after);
            enter_mode();
        } else {
            store_pc(T0, sf ? cia_now + 4 : ((cia_now + 4) & 0xffffffffull));
            a.mov_imm(T0, L.exit_mode);
            a.str_off(T0, RS, L.rs_exit, 1);
            leave();
        }
        a.bind(same, a.pos());
        return result::done;
    }
    // Loads and stores: single (converted as the host converts) or double (the bits as they are).
    struct fp_access { op_id id; bool store, single, indexed, update; };
    static constexpr fp_access table[] = {
        {op_id::lfs, false, true, false, false}, {op_id::lfsu, false, true, false, true}, {op_id::lfsx, false, true, true, false},
        {op_id::lfsux, false, true, true, true}, {op_id::lfd, false, false, false, false}, {op_id::lfdu, false, false, false, true},
        {op_id::lfdx, false, false, true, false}, {op_id::lfdux, false, false, true, true}, {op_id::stfs, true, true, false, false},
        {op_id::stfsu, true, true, false, true}, {op_id::stfsx, true, true, true, false}, {op_id::stfsux, true, true, true, true},
        {op_id::stfd, true, false, false, false}, {op_id::stfdu, true, false, false, true}, {op_id::stfdx, true, false, true, false},
        {op_id::stfdux, true, false, true, true},
    };
    for (const fp_access &f : table) {
        if (id != f.id) continue;
        if (f.indexed ? !room({ra, rb}) : !room({ra})) return result::end_before;
        access k{};
        k.size = f.single ? 4 : 8;
        k.indexed = f.indexed;
        k.update = f.update;
        effective(op, k, f.update);
        uses_fp = true;
        if (f.store) {
            if (f.single) {
                fld(0, ft);
                a.fcvt_s_d(0, 0);
                a.fmov_w_s(T2, 0);
                a.rev32(T2, T2);
            } else {
                fld(0, ft);
                a.fmov_x_d(T2, 0);
                a.rev64(T2, T2);
            }
            note_site(index);
            a.str_reg(T2, WIN, T1, k.size);
        } else {
            note_site(index);
            a.ldr_reg(T2, WIN, T1, k.size);
            if (f.single) {
                a.rev32(T2, T2);
                a.fmov_s_w(0, T2);
                a.fcvt_d_s(0, 0);
                fst(0, ft);
            } else {
                a.rev64(T2, T2);
                a.fmov_d_x(0, T2);
                fst(0, ft);
            }
        }
        if (f.update) a.mov(W(ra), T0);
        return result::done;
    }
    // stfiwx: FRS's low word, as it is, at (rA|0) + rB.
    if (id == op_id::stfiwx) {
        if (!room({ra, rb})) return result::end_before;
        access k{};
        k.size = 4;
        k.indexed = true;
        effective(op, k, false);
        uses_fp = true;
        fld(0, ft);
        a.fmov_w_s(T2, 0); // its low word
        a.rev32(T2, T2);
        note_site(index);
        a.str_reg(T2, WIN, T1, 4);
        return result::done;
    }
    // Moves: the sign bit alone.
    if (id == op_id::fmr || id == op_id::fneg || id == op_id::fabs || id == op_id::fnabs) {
        uses_fp = true;
        fld(0, fb);
        if (id == op_id::fneg) a.fneg(0, 0);
        else if (id == op_id::fabs) a.fabs(0, 0);
        else if (id == op_id::fnabs) a.fabs(0, 0), a.fneg(0, 0);
        fst(0, ft);
        fp_record(op);
        return result::done;
    }
    // fsel: FRA >= 0 (a NaN is not; -0 is) picks FRC, else FRB.
    if (id == op_id::fsel) {
        uses_fp = true;
        fld(0, fa);
        fld(1, fc);
        fld(2, fb);
        a.fcmp_zero(0);
        a.fcsel(0, 1, 2, GE);
        fst(0, ft);
        fp_record(op);
        return result::done;
    }
    // Arithmetic: the host's double result, a single one rounded to single after, a negative
    // multiply-add's rounded result negated unless a NaN.
    {
        enum { none, ADD, SUB, MUL, DIV, SQRT, MADD, MSUB, RES, RSQRTE } k = none;
        bool single = false, negate = false;
        struct row { op_id id; int kind; bool single, negate; };
        static constexpr row rows[] = {
            {op_id::fadd, ADD, false, false}, {op_id::fadds, ADD, true, false}, {op_id::fsub, SUB, false, false}, {op_id::fsubs, SUB, true, false},
            {op_id::fmul, MUL, false, false}, {op_id::fmuls, MUL, true, false}, {op_id::fdiv, DIV, false, false}, {op_id::fdivs, DIV, true, false},
            {op_id::fsqrt, SQRT, false, false}, {op_id::fsqrts, SQRT, true, false}, {op_id::fres, RES, true, false},
            {op_id::frsqrte, RSQRTE, false, false}, {op_id::fmadd, MADD, false, false}, {op_id::fmadds, MADD, true, false},
            {op_id::fmsub, MSUB, false, false}, {op_id::fmsubs, MSUB, true, false}, {op_id::fnmadd, MADD, false, true},
            {op_id::fnmadds, MADD, true, true}, {op_id::fnmsub, MSUB, false, true}, {op_id::fnmsubs, MSUB, true, true},
        };
        for (const row &r : rows)
            if (id == r.id) k = static_cast<decltype(k)>(r.kind), single = r.single, negate = r.negate;
        if (k != none) {
            uses_fp = true;
            fld(0, fa);
            fld(1, fb);
            fld(2, fc);
            switch (k) {
                case ADD: a.fadd(3, 0, 1); break;
                case SUB: a.fsub(3, 0, 1); break;
                case MUL: a.fmul(3, 0, 2); break;
                case DIV: a.fdiv(3, 0, 1); break;
                case SQRT: a.fsqrt(3, 1); break;
                case MADD: a.fmadd(3, 0, 2, 1); break;  // a * c + b
                case MSUB: a.fnmsub(3, 0, 2, 1); break; // a * c - b
                case RES: a.fmov_d_one(4), a.fdiv(3, 4, 1); break;
                case RSQRTE: a.fsqrt(3, 1), a.fmov_d_one(4), a.fdiv(3, 4, 3); break;
                default: break;
            }
            if (single) a.fcvt_s_d(3, 3), a.fcvt_d_s(3, 3);
            if (negate) {
                a.fneg(4, 3);
                a.fcmp(3, 3);
                a.fcsel(3, 3, 4, VS);
            }
            fst(3, ft);
            fp_record(op);
            return result::done;
        }
    }
    if (id == op_id::frsp) {
        uses_fp = true;
        fld(0, fb);
        a.fcvt_s_d(0, 0);
        a.fcvt_d_s(0, 0);
        fst(0, ft);
        fp_record(op);
        return result::done;
    }
    if (id == op_id::fcfid) {
        uses_fp = true;
        fld(0, fb);
        a.fmov_x_d(T0, 0);
        a.scvtf_d_x(0, T0);
        fst(0, ft);
        fp_record(op);
        return result::done;
    }
    // To integer: saturating, a NaN 0x80000000 (word, nothing above) or the sign bit (doubleword);
    // a word result's upper word its sign extension.
    if (id == op_id::fctiw || id == op_id::fctiwz || id == op_id::fctid || id == op_id::fctidz) {
        uses_fp = true;
        const bool word = name[4] == 'w', zero = name.back() == 'z';
        fld(0, fb);
        // fctiw/fctid in FPSCR[RN]'s mode, which the host's FPCR follows in the chain: to an
        // integral value in it, then exact.
        if (!zero) a.frinti_d(0, 0);
        a.fcvtzs(T0, 0, !word);
        if (word) a.sxtw(T0, T0);
        a.mov_imm(T1, word ? 0x80000000ull : 0x8000000000000000ull);
        a.fcmp(0, 0);
        a.csel(T0, T1, T0, VS);
        a.fmov_d_x(1, T0);
        fst(1, ft);
        fp_record(op);
        return result::done;
    }
    // Compares: CR field BF and FPSCR[FPCC] (8 less, 4 greater, 2 equal, 1 unordered).
    if (id == op_id::fcmpu || id == op_id::fcmpo) {
        uses_fp = true;
        // XBOX360_JIT_FCMP_CALL=1: the interpreter's compare, called (to bisect).
        static const bool by_call = test_env("XBOX360_JIT_FCMP_CALL") != nullptr;
        if (by_call)
            if (const op_entry *e = PPC::decode(op); e && e->exec) return call_interpreter(op, e);
        fld(0, fa);
        fld(1, fb);
        a.fcmp(0, 1);
        a.cset(T0, MI);
        a.cset(T1, GT);
        a.cset(T2, EQ);
        a.cset(T3, VS);
        a.lsl_imm(T0, T0, 3, false);
        a.orr(T0, T0, T1, false, 0, 2);
        a.orr(T0, T0, T2, false, 0, 1);
        a.orr(T0, T0, T3, false);
        a.str_off(T0, CPU, L.crf + f_crf(op), 1);
        a.ldr_off(T1, CPU, L.fpscr, 4);
        a.bfi(T1, T0, 12, 4, false);
        a.str_off(T1, CPU, L.fpscr, 4);
        // XBOX360_JIT_FCMP_FLUSH=v: the FP and vector cache cleaned and forgotten after it; =g: the
        // dirty GPRs stored and counted clean (the host registers kept). To bisect.
        static const char *flush = test_env("XBOX360_JIT_FCMP_FLUSH");
        // XBOX360_JIT_FCMP_FLUSH_RANGE=lo,hi (hex): the flush only at sites in [lo, hi).
        static const std::pair<u64, u64> range = [] {
            const char *r = test_env("XBOX360_JIT_FCMP_FLUSH_RANGE");
            if (!r) return std::pair<u64, u64>{0, ~0ull};
            char *end = nullptr;
            const u64 lo = std::strtoull(r, &end, 16);
            return std::pair<u64, u64>{lo, end && *end == ',' ? std::strtoull(end + 1, nullptr, 16) : ~0ull};
        }();
        // XBOX360_JIT_FCMP_LIST=1: each native fcmpu site printed as it is compiled.
        static const bool list = test_env("XBOX360_JIT_FCMP_LIST") != nullptr;
        if (list) std::fprintf(stderr, "[jit fcmp site] %08llx\n", static_cast<unsigned long long>(cia_now));
        const bool in_range = cia_now >= range.first && cia_now < range.second;
        if (flush && flush[0] == 'v' && in_range) {
            vclean();
            vforget();
            d1_vbase = false;
        } else if (flush && flush[0] == 'c' && in_range) {
            vclean();
        } else if (flush && flush[0] == 'g') {
            for (u32 r = 0; r < 32; ++r)
                if (dirty >> r & 1) a.str_off(host[r], CPU, L.gpr + 8 * r, 8);
            dirty = 0;
        }
        static const bool check = test_env("XBOX360_JIT_FCMP_CHECK") != nullptr;
        if (check) {
            // The operands as native code compared them, on the stack for the check; =2 also every
            // FPR the cache holds clean.
            static const bool cache_check = test_env("XBOX360_JIT_FCMP_CHECK")[0] == '2';
            u32 held = 0;
            a.sub_imm(SP, SP, 304);
            a.str_d(0, SP, 16);
            a.str_d(1, SP, 24);
            if (cache_check) {
                u32 at = 32;
                for (u32 r = 0; r < 32; ++r)
                    if (vr_host[FKEY + r] != 0xff && !vdirty(FKEY + r)) {
                        a.str_d(vr_host[FKEY + r], SP, at);
                        at += 8;
                        held |= 1u << r;
                    }
            }
            write_back();
            dirty = 0;
            vr_dirty[0] = vr_dirty[1] = vr_dirty[2] = 0;
            for (u32 g = 0; g < 32; ++g)
                if (host[g] != 0xff && host[g] <= 8) {
                    free_regs[free_count++] = host[g];
                    host[g] = 0xff;
                    loaded &= ~(1u << g);
                }
            evicted = true;
            a.str_off(30, SP, 0, 8);
            a.mov(0, CPU);
            a.mov_imm(1, op);
            a.mov_imm(2, cia_now);
            a.add_imm(3, SP, 16);
            a.mov_imm(D0, reinterpret_cast<u64>(&check_fcmp));
            budget_out();
            a.blr(D0);
            if (cache_check && held) {
                a.mov(0, CPU);
                a.mov_imm(1, held);
                a.mov_imm(2, cia_now);
                a.add_imm(3, SP, 16);
                a.mov_imm(D0, reinterpret_cast<u64>(&check_fcmp_cache));
                a.blr(D0);
            }
            budget_in();
            a.ldr_off(30, SP, 0, 8);
            a.add_imm(SP, SP, 304);
            vforget();
            d1_vbase = false;
        }
        return result::done;
    }
    return result::end_before;
}
