// XBOX360_JIT_NO_FLAGS: a bc always reads its CR bit from memory (to bisect the flags' reuse).
bool no_flag_fusion() {
    static const bool off = test_env("XBOX360_JIT_NO_FLAGS") != nullptr;
    return off;
}

// XBOX360_JIT_SKIP=name,name,...: native code stops before those instructions (to bisect an
// emitter against the CI).
bool skipped(std::string_view name) {
    static const std::string list = [] {
        const char *v = test_env("XBOX360_JIT_SKIP");
        return v ? "," + std::string(v) + "," : std::string();
    }();
    return !list.empty() && list.find("," + std::string(name) + ",") != std::string::npos;
}

compiler::result compiler::emit(u32 op, u64 cia, u32 index) {
    cia_now = cia;
    d1_vbase = false;
    pending_flags = flags_field >= 0 && a.pos() == flags_pos && !no_flag_fusion() ? flags_field : -1;
    flags_field = -1;
    pending_carry = a.pos() == carry_pos && !no_flag_fusion();
    carry_pos = ~0u;
    const op_entry *e = PPC::decode(op);
    if (!e) return result::end_before;
    const std::string_view name = e->name;
    const op_id id = e->id;
    if (skipped(name)) return result::end_before;
    if (cr_pending >= 0 && !keeps_cr(id, op) && !keeps_cr_unit(name, op)) cr_sync();
    // Nothing is stored before an access: a fault's handler writes the dirty FPRs and VRs back
    // from the NEON registers the abort vector saved, by the site's map (note_site: vkey/vhost).
    const bool rc = f_rc(op);
    const u32 rd = f_rd(op), ra = f_ra(op), rb = f_rb(op);
    const auto next_address = [&](u64 v) { return sf ? v : (v & 0xffffffffull); };

    // or r31,r31,r31, the very-low-priority hint at the top of the kernel's spin loops (its spin lock at 0x80070178, its
    // rendezvous' waits): where the machine says this thread's sibling on its host thread has work (core::spin_yield),
    // out after it with the chunk ended (an event exit), 2 noted for the machine, so the sibling runs rather than this
    // spinning out its slice. Else nothing: the hint is a no-op.
    if (op == 0x7ffffb78u) {
        // The console's thread gives its core up for 16 cycles (5 ns) here, and the spin counts round it were chosen with
        // that in every round: as many host pauses first as the machine asks for (layout::spin_pause). An isb: the one
        // instruction that takes time on Apple's cores (7.75 ns on an M4; yield and nop take none).
        for (u32 k = 0; k < L.spin_pause; ++k) a.put(0xd5033fdfu);
        if (L.spin_yield) {
            a.ldr_off(T1, CPU, L.spin_yield, 1);
            const u32 stay = a.cbz(T1);
            write_back();
            refund(index);
            a.movz(T1, 2, 0, false);
            a.str_off(T1, CPU, L.spin_yield, 1);
            store_pc(T0, next_address(cia + 4));
            a.mov_imm(T0, L.exit_event);
            a.str_off(T0, RS, L.rs_exit, 1);
            leave();
            a.bind(stay, a.pos());
        }
        return result::done;
    }
    // or rN,rN,rN for N of 1-3 and 5-7: the chip's thread priority hints (1 low, 2 medium, 3 high; 6, 5 and 7 between
    // and above). No-ops; the number is noted for the machine's census of how long threads run at each.
    if ((op & 0xfc0007ffu) == 0x7c000378u && rd == ra && ra == rb && rd >= 1 && rd <= 7 && rd != 4) {
        if (L.smt_priority) {
            a.movz(T1, rd, 0, false);
            a.str_off(T1, CPU, L.smt_priority, 1);
        }
        return result::done;
    }
    if (id == op_id::addi || id == op_id::addis) {
        if (!room({rd, ra})) return result::end_before;
        const i64 imm = id == op_id::addi ? f_simm(op) : static_cast<i64>(f_simm(op)) * 65536;
        if (ra == 0) {
            a.mov_imm(W(rd), static_cast<u64>(imm));
        } else {
            const u32 s = R(ra);
            add_const(W(rd), s, imm);
        }
        return result::done;
    }
    if (id == op_id::mulli) {
        if (!room({rd, ra})) return result::end_before;
        const u32 s = R(ra);
        a.mov_imm(T0, static_cast<u64>(static_cast<i64>(f_simm(op))));
        a.mul(W(rd), s, T0);
        return result::done;
    }
    if (id == op_id::subfic) {
        if (!room({rd, ra})) return result::end_before;
        const u32 s = R(ra);
        a.mov_imm(T0, static_cast<u64>(static_cast<i64>(f_simm(op))));
        // CA: no borrow of imm - rA, in the mode's width; the value in 64 bits.
        a.cmp(T0, s, sf);
        a.cset(T1, HS);
        a.sub(W(rd), T0, s);
        set_ca(T1);
        carry_pos = a.pos(); // C: the CA stored
        return result::done;
    }
    if (id == op_id::ori || id == op_id::oris || id == op_id::xori || id == op_id::xoris || id == op_id::andi_rc || id == op_id::andis_rc) {
        if (!room({rd, ra})) return result::end_before;
        const bool shifted = name.back() == 's' || id == op_id::andis_rc;
        const u64 v = shifted ? static_cast<u64>(f_uimm(op)) << 16 : f_uimm(op);
        const u32 s = R(rd);
        if (name[0] == 'o') orr_const(W(ra), s, v);
        else if (name[0] == 'x') eor_const(W(ra), s, v);
        else {
            const u32 d = W(ra);
            and_const(d, s, v);
            record(d);
        }
        return result::done;
    }
    {
        enum { none, AND, ANDC, OR, ORC, XOR, NAND, NOR, EQV, SLW, SRW, SLD, SRD } kind = none;
        if (id == op_id::and_) kind = AND;
        else if (id == op_id::andc) kind = ANDC;
        else if (id == op_id::or_) kind = OR;
        else if (id == op_id::orc) kind = ORC;
        else if (id == op_id::xor_) kind = XOR;
        else if (id == op_id::nand) kind = NAND;
        else if (id == op_id::nor) kind = NOR;
        else if (id == op_id::eqv) kind = EQV;
        else if (id == op_id::slw) kind = SLW;
        else if (id == op_id::srw) kind = SRW;
        else if (id == op_id::sld) kind = SLD;
        else if (id == op_id::srd) kind = SRD;
        if (kind != none) {
            if (!room({rd, ra, rb})) return result::end_before;
            const u32 s = R(rd), b = R(rb);
            const u32 d = W(ra);
            switch (kind) {
                case AND: a.and_(d, s, b); break;
                case ANDC: a.bic(d, s, b); break;
                case OR: a.orr(d, s, b); break;
                case ORC: a.orn(d, s, b); break;
                case XOR: a.eor(d, s, b); break;
                case NAND: a.and_(d, s, b), a.mvn(d, d); break;
                case NOR: a.orr(d, s, b), a.mvn(d, d); break;
                case EQV: a.eon(d, s, b); break;
                case SLW: // (zext32(s) << (b & 63)) & 0xffffffff
                    a.and_imm(T0, b, 63);
                    a.uxtw(T1, s);
                    a.lslv(T1, T1, T0);
                    a.uxtw(d, T1);
                    break;
                case SRW: // zext32(s) >> (b & 63)
                    a.and_imm(T0, b, 63);
                    a.uxtw(T1, s);
                    a.lsrv(d, T1, T0);
                    break;
                case SLD: // (b & 64) ? 0 : s << (b & 63)
                case SRD:
                    a.and_imm(T0, b, 63);
                    if (kind == SLD) a.lslv(T1, s, T0);
                    else a.lsrv(T1, s, T0);
                    a.tst_imm(b, 64);
                    a.csel(d, ZR, T1, NE);
                    break;
                default: break;
            }
            if (rc) record(d);
            return result::done;
        }
    }
    if (id == op_id::extsb || id == op_id::extsh || id == op_id::extsw || id == op_id::cntlzw || id == op_id::cntlzd) {
        if (!room({rd, ra})) return result::end_before;
        const u32 s = R(rd);
        const u32 d = W(ra);
        if (id == op_id::extsb) a.sxtb(d, s);
        else if (id == op_id::extsh) a.sxth(d, s);
        else if (id == op_id::extsw) a.sxtw(d, s);
        else if (id == op_id::cntlzw) a.clz(d, s, false); // a 32-bit result clears the upper word
        else a.clz(d, s);
        if (rc) record(d);
        return result::done;
    }
    if (!f_oe(op) && (id == op_id::add || id == op_id::subf || id == op_id::mullw || id == op_id::mulld || id == op_id::neg)) {
        if (!room({rd, ra, rb})) return result::end_before;
        const u32 x = R(ra);
        const u32 y = id == op_id::neg ? 0 : R(rb);
        const u32 d = W(rd);
        if (id == op_id::add) a.add(d, x, y);
        else if (id == op_id::subf) a.sub(d, y, x);
        else if (id == op_id::mullw) a.smull(d, x, y);
        else if (id == op_id::mulld) a.mul(d, x, y);
        else a.neg(d, x);
        if (rc) record(d);
        return result::done;
    }
    // The carrying adds: a + b + carry_in (ppc_ops.cpp's add3), CA from the mode's width: a 64-bit
    // carry, or the low words' (an adcs on the w registers). OE forms are the interpreter's.
    {
        enum operand { REG, NOT_REG, ZERO, ONES, IMM };
        struct row { op_id id; operand a, b; int carry_in; bool record_always; };
        static constexpr row rows[] = {
            {op_id::addc, REG, REG, 0, false}, {op_id::adde, REG, REG, -1, false}, {op_id::addze, REG, ZERO, -1, false},
            {op_id::addme, REG, ONES, -1, false}, {op_id::subfc, NOT_REG, REG, 1, false}, {op_id::subfe, NOT_REG, REG, -1, false},
            {op_id::subfze, NOT_REG, ZERO, -1, false}, {op_id::subfme, NOT_REG, ONES, -1, false},
            {op_id::addic, REG, IMM, 0, false}, {op_id::addic_rc, REG, IMM, 0, true},
        };
        for (const row &r : rows) {
            if (id != r.id) continue;
            const bool imm = r.b == IMM;
            if (!imm && f_oe(op)) return result::end_before;
            if (r.b == REG ? !room({rd, ra, rb}) : !room({rd, ra})) return result::end_before;
            const u32 x = R(ra);
            u32 xa = x;
            if (r.a == NOT_REG) a.mvn(T1, x), xa = T1;
            u32 yb = ZR;
            if (r.b == REG) yb = R(rb);
            else if (r.b == ONES) a.movn(T2, 0, 0), yb = T2;
            else if (r.b == IMM) a.mov_imm(T2, static_cast<u64>(static_cast<i64>(f_simm(op)))), yb = T2;
            // C = carry_in: from XER[CA] (bit 29), still in C from the instruction before, or a
            // constant. Nothing up to the adcs below sets the flags (the adc neither).
            if (r.carry_in < 0) {
                if (!pending_carry) {
                    a.ldr_off(T3, CPU, L.xer, 4);
                    a.ubfm(T3, T3, 29, 29, false);
                    a.cmp_imm(T3, 1, false);
                }
            } else if (r.carry_in == 1) a.cmp(ZR, ZR);
            else a.cmn_imm(ZR, 0);
            if (sf) {
                a.adcs(T0, xa, yb);
            } else {
                a.adc(T0, xa, yb);
                a.adcs(ZR, xa, yb, false);
            }
            a.cset(T4, HS);
            set_ca(T4);
            const u32 d = W(rd);
            a.mov(d, T0);
            // addic is a D-form: its bit 0 is the immediate's, not Rc (addic. is the opcode).
            if ((rc && !imm) || r.record_always) record(d);
            else carry_pos = a.pos(); // C: the CA stored
            return result::done;
        }
    }
    if (id == op_id::dcbt || id == op_id::dcbtst || id == op_id::dcbf || id == op_id::dcbst) {
        // The interpreter's no-op (no caches are modelled), reported as it reports it.
        report_unmodelled("ppc instruction run as a no-op (no caches are modelled)", e->name);
        return result::done;
    }
    if (!f_oe(op) && (id == op_id::mulhw || id == op_id::mulhwu || id == op_id::divw || id == op_id::divwu)) {
        if (!room({rd, ra, rb})) return result::end_before;
        const u32 x = R(ra), y = R(rb);
        if (id == op_id::mulhw) {
            a.smull(T0, x, y);
            a.asr_imm(W(rd), T0, 32);
        } else if (id == op_id::mulhwu) {
            a.umull(T0, x, y);
            a.lsr_imm(W(rd), T0, 32);
        } else if (id == op_id::divwu) {
            a.udiv(W(rd), x, y, false); // by zero: 0, as the interpreter's
        } else {
            // By zero: 0 (the host's too); the most negative by -1: 0, not the host's overflow.
            a.sdiv(T0, x, y, false);
            a.mov_imm(T1, 0x80000000ull);
            a.cmp(x, T1, false);
            a.ccmn_imm(y, 1, 0, EQ, false);
            a.csel(W(rd), ZR, T0, EQ, false);
        }
        if (rc) record(host[rd]);
        return result::done;
    }
    // sraw: as srawi by rB's low six bits; above 31 every bit is the sign (CA: the sign).
    if (id == op_id::sraw) {
        if (!room({rd, ra, rb})) return result::end_before;
        const u32 s = R(rd), b = R(rb);
        a.and_imm(T0, b, 63);
        a.movz(T1, 31, 0);
        a.cmp(T0, T1);
        a.csel(T1, T0, T1, LS);
        a.movn(T2, 0, 0, false);
        a.lslv(T2, T2, T1, false);   // ~mask, 32 bits
        a.bic(T3, s, T2, false);     // s & mask
        a.cmp_imm(T3, 0, false);
        a.cset(T3, NE);
        a.cmp_imm(T0, 31);
        a.cset(T4, HI);
        a.orr(T3, T3, T4, false);
        a.lsr_imm(T4, s, 31, false);
        a.and_(T3, T3, T4, false);
        a.asrv(T0, s, T1, false);
        set_ca(T3);
        const u32 d = W(ra);
        a.sxtw(d, T0);
        if (rc) record(d);
        return result::done;
    }
    if (!f_oe(op) && (id == op_id::divd || id == op_id::divdu)) {
        if (!room({rd, ra, rb})) return result::end_before;
        const u32 x = R(ra), y = R(rb);
        if (id == op_id::divdu) a.udiv(W(rd), x, y); // by zero: 0
        else {
            a.sdiv(T0, x, y);
            a.mov_imm(T1, 0x8000000000000000ull);
            a.cmp(x, T1);
            a.ccmn_imm(y, 1, 0, EQ);
            a.csel(W(rd), ZR, T0, EQ);
        }
        if (rc) record(host[rd]);
        return result::done;
    }
    if (id == op_id::srad || id == op_id::sradi) {
        if (id == op_id::srad ? !room({rd, ra, rb}) : !room({rd, ra})) return result::end_before;
        const u32 s = R(rd);
        if (id == op_id::sradi) {
            const u32 n = rb | ((op & 2) << 4);
            if (n == 0) a.mov(T3, ZR, false);
            else {
                a.tst_imm(s, (n == 64 ? ~0ull : (1ull << n) - 1));
                a.cset(T3, NE);
                a.lsr_imm(T4, s, 63);
                a.and_(T3, T3, T4, false);
            }
            a.asr_imm(T0, s, n);
        } else {
            // n = rB & 127; above 63 every bit is the sign (CA: the sign).
            const u32 b = R(rb);
            a.and_imm(T0, b, 127);
            a.movz(T1, 63, 0);
            a.cmp(T0, T1);
            a.csel(T1, T0, T1, LS);
            a.movn(T2, 0, 0);
            a.lslv(T2, T2, T1);             // ~mask for n <= 63
            a.tst(s, T2);                   // s & ~(~mask) ... recomputed below
            a.bic(T3, s, T2);               // s & mask
            a.cmp_imm(T3, 0);
            a.cset(T3, NE);
            a.cmp(T0, T1);                  // n > 63
            a.cset(T4, HI);
            a.orr(T3, T3, T4, false);
            a.lsr_imm(T4, s, 63);
            a.and_(T3, T3, T4, false);
            a.asrv(T0, s, T1);
        }
        set_ca(T3);
        const u32 d = W(ra);
        a.mov(d, T0);
        if (rc) record(d);
        return result::done;
    }
    if (id == op_id::mtcrf) {
        if (!room({rd})) return result::end_before;
        const u32 fxm = (op >> 12) & 0xff, v = R(rd);
        for (u32 f = 0; f < 8; ++f)
            if (fxm & (0x80u >> f)) {
                a.ubfm(T0, v, 28 - 4 * f, 31 - 4 * f, false);
                a.str_off(T0, CPU, L.crf + f, 1);
            }
        return result::done;
    }
    // The traps: the condition (ppc_ops.cpp's trap_condition, words compared as their sign
    // extensions) computed here; where it holds, native code leaves at the trap, refunded, and the
    // interpreter runs it (the Program interrupt). Where it does not, nothing happens.
    if (id == op_id::tw || id == op_id::twi || id == op_id::td || id == op_id::tdi) {
        const bool imm = name.back() == 'i', dword = name[1] == 'd';
        if (imm ? !room({ra}) : !room({ra, rb})) return result::end_before;
        const u32 to = rd;
        if (!to) return result::done;
        const u32 x = R(ra);
        if (imm) {
            const i64 v = f_simm(op);
            if (v >= 0 && v < 4096) a.cmp_imm(x, static_cast<u32>(v), dword);
            else if (v < 0 && v > -4096) a.cmn_imm(x, static_cast<u32>(-v), dword);
            else a.mov_imm(T3, static_cast<u64>(v)), a.cmp(x, T3, dword);
        } else {
            a.cmp(x, R(rb), dword);
        }
        a.movz(T0, 0, 0, false);
        const cond conds[5] = {LT, GT, EQ, LO, HI};
        for (u32 i = 0; i < 5; ++i)
            if (to & (0x10u >> i)) a.cset(T1, conds[i]), a.orr(T0, T0, T1, false);
        const u32 fine = a.cbz(T0);
        write_back();
        refund(index - 1); // the trap and everything after it: refund n - index
        store_pc(T0, cia);
        a.mov_imm(T0, L.exit_interp);
        a.str_off(T0, RS, L.rs_exit, 1);
        leave();
        a.bind(fine, a.pos());
        return result::done;
    }
    // The reservation (ppc_ops.cpp's reserve_load and store_conditional): the load-and-reserve
    // records the address (in the mode's width) and the value; the store-conditional, where its
    // thread holds the reservation on that address, swaps the value read for its own if memory still
    // holds it (one casal on the window: the machine's threaded path does the same compare and
    // swap). A device or a page the window cannot hold faults there and leaves for the interpreter.
    // (stdcx. was the interpreter's until 2026-12-05: its width was taken from the name's second
    // letter, a 't', so it swapped a word; the 1888 boot diverged at 0x80053AE8.)
    if (id == op_id::lwarx || id == op_id::ldarx || id == op_id::stwcx_rc || id == op_id::stdcx_rc) {
        if (PPC::reserve_check() || keyed || !room({rd, ra, rb})) return result::end_before; // (the check, and keyed code's: the interpreter's)
        const bool dword = id == op_id::ldarx || id == op_id::stdcx_rc;
        const u32 size = dword ? 8 : 4;
        access k{};
        k.size = size;
        k.indexed = true;
        effective(op, k, sf);
        const u32 key = sf ? T0 : T1; // ea_mode(ea)
        if (name[0] == 'l') {
            note_site(index);
            a.ldr_reg(T2, WIN, T1, size);
            if (dword) a.rev64(T2, T2);
            else a.rev32(T2, T2);
            a.mov(W(rd), T2);
            a.str_off(key, CPU, L.reserve_ea, 8);
            a.str_off(T2, CPU, L.reserve_value, 8);
            a.movz(T3, 1, 0, false);
            a.str_off(T3, CPU, L.reserved, 1);
            if (PPC::strong_order()) a.dmb_ish();
            return result::done;
        }
        const u32 v = R(rd);
        a.ldr_off(T2, CPU, L.reserved, 1);
        const u32 none = a.cbz(T2);
        a.ldr_off(T2, CPU, L.reserve_ea, 8);
        a.cmp(T2, key);
        const u32 other = a.b_cond(NE);
        a.add(T3, WIN, T1);
        a.ldr_off(T2, CPU, L.reserve_value, 8);
        if (dword) a.rev64(T2, T2), a.rev64(D0, v);
        else a.rev32(T2, T2), a.rev32(D0, v);
        a.mov(T4, T2);
        note_site(index);
        a.casal(T2, D0, T3, dword);
        a.cmp(T2, T4, dword);
        a.cset(T2, EQ);
        const u32 done = a.b();
        a.bind(none, a.pos());
        a.bind(other, a.pos());
        a.movz(T2, 0, 0, false);
        a.bind(done, a.pos());
        // The wake on store-conditionals (PPC::store_wake_mask, set before any block is built): a
        // successful one calls into C while a thread is parked on a polled word, with the address as the
        // reservation holds it. Everything the call may clobber that this code holds (the GPR cache's
        // x0-x8, T0-T4 with the store's result and address, the lazy CR in x14, the budget in x15, D1,
        // x30, v8-v31) is kept on the stack over it.
        if (PPC::store_wake_mask) {
            const u32 failed = a.cbz(T2);
            a.mov_imm(T3, reinterpret_cast<u64>(PPC::store_wake_mask));
            a.ldr_off(T3, T3, 0, 4);
            const u32 none_parked = a.cbz(T3);
            constexpr u32 FRAME = 528; // x0-x13, x14, x15, x17, x30 (144 bytes), q8-q31 (384)
            a.sub_imm(SP, SP, FRAME);
            a.stp(0, 1, SP, 0);
            a.stp(2, 3, SP, 16);
            a.stp(4, 5, SP, 32);
            a.stp(6, 7, SP, 48);
            a.stp(8, T0, SP, 64);
            a.stp(T1, T2, SP, 80);
            a.stp(T3, T4, SP, 96);
            a.stp(CRSNAP, BUD, SP, 112);
            a.stp(D1, 30, SP, 128);
            for (u32 q = 8; q < 32; ++q) a.str_q(q, SP, 144 + 16 * (q - 8));
            a.mov(1, key);
            a.mov_imm(0, reinterpret_cast<u64>(PPC::store_wake_ctx));
            a.mov_imm(D0, reinterpret_cast<u64>(PPC::store_wake));
            call_c(3);
            for (u32 q = 8; q < 32; ++q) a.ldr_q(q, SP, 144 + 16 * (q - 8));
            a.ldp(D1, 30, SP, 128);
            a.ldp(CRSNAP, BUD, SP, 112);
            a.ldp(T3, T4, SP, 96);
            a.ldp(T1, T2, SP, 80);
            a.ldp(8, T0, SP, 64);
            a.ldp(6, 7, SP, 48);
            a.ldp(4, 5, SP, 32);
            a.ldp(2, 3, SP, 16);
            a.ldp(0, 1, SP, 0);
            a.add_imm(SP, SP, FRAME);
            a.bind(none_parked, a.pos());
            a.bind(failed, a.pos());
        }
        a.str_off(ZR, CPU, L.reserved, 1);
        // CR0: EQ where stored, and SO.
        a.lsl_imm(T2, T2, 1, false);
        a.ldr_off(T1, CPU, L.xer, 4);
        a.orr(T2, T2, T1, false, 1, 31);
        a.str_off(T2, CPU, L.crf, 1);
        return result::done;
    }
    // dcbz (dcbz128 with bit 21): 32 (128) zero bytes at the address aligned down to them, as the
    // interpreter's 8-byte writes; all in one aligned block, so the first store faults where any
    // would.
    if (id == op_id::dcbz) {
        if (!room({ra, rb})) return result::end_before;
        const u32 size = (op & (1u << 21)) ? 128 : 32;
        access k{};
        k.size = 8;
        k.indexed = true;
        effective(op, k);
        a.and_imm(T1, T1, ~static_cast<u64>(size - 1));
        a.add(T1, WIN, T1);
        for (u32 off = 0; off < size; off += 16) {
            note_site(index);
            a.stp(ZR, ZR, T1, static_cast<i32>(off));
        }
        return result::done;
    }
    // isync (context_synchronize): a staged HRMOR takes effect there, a mapping change: out before it
    // for the interpreter where one is staged; else nothing to do.
    if (id == op_id::isync) {
        if (L.hrmor_staged == ~0u) return result::end_before;
        if (PPC::strong_order()) a.dmb_ish();
        load_far(T0, CPU, L.shared, 8);
        load_far(T0, T0, L.hrmor_staged, 1);
        const u32 none = a.cbz(T0);
        write_back();
        refund(index - 1); // this instruction and everything after it
        store_pc(T0, cia);
        a.mov_imm(T0, L.exit_interp);
        a.str_off(T0, RS, L.rs_exit, 1);
        leave();
        a.bind(none, a.pos());
        return result::done;
    }
    // The SPRs that are only storage (no effect on the machine), read or written; DEC and PVR read.
    if (id == op_id::mfspr || id == op_id::mtspr) {
        struct row { u32 spr, off, size; bool write; };
        const row rows[] = {
            {1, L.xer, 4, true}, {18, L.dsisr, 8, true}, {19, L.dar, 8, true}, {22, L.dec, 4, false},
            {26, L.srr0, 8, true}, {27, L.srr1, 8, true}, {272, L.sprg, 8, true}, {273, L.sprg + 8, 8, true},
            {274, L.sprg + 16, 8, true}, {275, L.sprg + 24, 8, true}, {287, L.pvr, 4, false},
            {304, L.hsprg, 8, true}, {305, L.hsprg + 8, 8, true}, {314, L.hsrr0, 8, true}, {315, L.hsrr1, 8, true},
        };
        const u32 number = ((op >> 16) & 31) | (((op >> 11) & 31) << 5);
        // Free running, DEC follows the live time base (core::read_dec): its cell reads it.
        if (number == 22 && live_time_base) return result::end_before;
        // The TLB access registers: storage, but for 947's write (selects the entry) and 948's
        // (commits it), which stay the interpreter's.
        if (number >= 946 && number <= 951 && L.tlb_access) {
            const bool write = id == op_id::mtspr;
            if (write && (number == 947 || number == 948)) return result::end_before;
            if (!room({rd})) return result::end_before;
            const u32 off = L.tlb_access + 8 * (number - 946);
            if (write) {
                const u32 v = R(rd);
                if (buffer::fits(8, off)) a.str_off(v, CPU, off, 8);
                else a.mov_imm(T4, off), a.str_reg(v, CPU, T4, 8);
            } else load_far(W(rd), CPU, off, 8);
            return result::done;
        }
        // Reads of the thread pair's shared registers without effects: HID0/1/4/6, LPCR, LPIDR,
        // TSCR, TTR.
        if (id == op_id::mfspr) {
            u32 off = ~0u;
            if (number == 1008 || number == 1009 || number == 1012 || number == 1017)
                off = L.sh_hid == ~0u ? ~0u : L.sh_hid + 8 * (number == 1008 ? 0 : number == 1009 ? 1 : number == 1012 ? 4 : 6);
            else if (number == 318) off = L.sh_lpcr;
            else if (number == 319) off = L.sh_lpidr;
            else if (number == 921) off = L.sh_tscr;
            else if (number == 922) off = L.sh_ttr;
            if (off != ~0u) {
                if (!room({rd})) return result::end_before;
                load_far(T0, CPU, L.shared, 8);
                load_far(W(rd), T0, off, 8);
                return result::done;
            }
        }
        for (const row &r : rows) {
            if (r.spr != number || !r.off) continue;
            const bool write = id == op_id::mtspr;
            if (write && !r.write) return result::end_before;
            if (!room({rd})) return result::end_before;
            if (write) {
                const u32 v = R(rd);
                if (r.size == 4) a.str_off(v, CPU, r.off, 4); // the low word, as the u32 member takes it
                else a.str_off(v, CPU, r.off, 8);
            } else {
                const u32 dst = W(rd);
                load_far(dst, CPU, r.off, r.size); // a word zero-extended
            }
            return result::done;
        }
    }
    if (id == op_id::sync || id == op_id::eieio || id == op_id::tlbsync) {
        a.dmb_ish();
        return result::done;
    }
    // mtmsrd L=1: EE and RI from rS. Where EE is then set, the interpreter asks the machine for a
    // pending interrupt right after (core::run, ee_check): native code leaves at the next
    // instruction for the loop to ask the same, where the thread's irq_hint says one may be pending
    // (the kernel's spinlocks and IRQL changes set EE again each time: most find nothing).
    if (id == op_id::mtmsrd && ((op >> 16) & 1)) {
        if (!room({rd})) return result::end_before;
        const u32 v = R(rd);
        constexpr u64 EE_RI = MSR_EE | MSR_RI;
        a.ldr_off(T0, CPU, L.msr, 8);
        and_const(T0, T0, ~EE_RI);
        and_const(T1, v, EE_RI);
        a.orr(T0, T0, T1);
        a.str_off(T0, CPU, L.msr, 8);
        a.tst_imm(T0, MSR_EE);
        const u32 stay = a.b_cond(EQ);
        u32 quiet = ~0u;
        if (L.irq_hint) {
            a.ldr_off(T1, CPU, L.irq_hint, 1);
            quiet = a.cbz(T1);
        }
        write_back();
        refund(index);
        leave_ee(next_address(cia + 4));
        a.bind(stay, a.pos());
        if (quiet != ~0u) a.bind(quiet, a.pos());
        return result::done;
    }
    // mtmsr and mtmsrd L=0: on in this trace where only EE and RI change (an interrupt let through as mtmsrd L=1's), else
    // on in the new mode (a64_mode_stub).
    if (id == op_id::mtmsr || id == op_id::mtmsrd) {
        if (!native_modes() || (keyed && next_address(cia + 4) >> 31) || !room({rd})) return result::end_before;
        const u32 v = R(rd);
        constexpr u64 EE_RI = MSR_EE | MSR_RI;
        a.ldr_off(T0, CPU, L.msr, 8);
        if (id == op_id::mtmsrd) a.mov(T1, v);
        else { // the low word alone
            and_const(T1, T0, 0xffffffff00000000ull);
            a.uxtw(T2, v);
            a.orr(T1, T1, T2);
        }
        a.str_off(T1, CPU, L.msr, 8);
        a.eor(T2, T0, T1);
        and_const(T2, T2, ~EE_RI);
        const u32 same_mode = a.cbz(T2, 0, true);
        write_back();
        refund(index);
        a.ldr_off(T0, CPU, L.msr, 8);
        full_pc(T1, next_address(cia + 4));
        enter_mode();
        a.bind(same_mode, a.pos());
        a.tst_imm(T1, MSR_EE);
        const u32 stay = a.b_cond(EQ);
        u32 quiet = ~0u;
        if (L.irq_hint) {
            a.ldr_off(T2, CPU, L.irq_hint, 1);
            quiet = a.cbz(T2);
        }
        write_back();
        refund(index);
        leave_ee(next_address(cia + 4));
        a.bind(stay, a.pos());
        if (quiet != ~0u) a.bind(quiet, a.pos());
        return result::done;
    }
    // rfid and hrfid: the MSR and PC from the save and restore registers, on in that mode. A staged HRMOR (which they apply,
    // as isync does) is the interpreter's.
    if (id == op_id::rfid || id == op_id::hrfid) {
        if (!native_modes() || L.hrmor_staged == ~0u) return result::end_before;
        load_far(T0, CPU, L.shared, 8);
        load_far(T0, T0, L.hrmor_staged, 1);
        const u32 none_staged = a.cbz(T0);
        write_back();
        refund(index - 1); // this instruction too
        store_pc(T0, cia);
        a.mov_imm(T0, L.exit_interp);
        a.str_off(T0, RS, L.rs_exit, 1);
        leave();
        a.bind(none_staged, a.pos());
        write_back();
        load_far(T0, CPU, id == op_id::rfid ? L.srr1 : L.hsrr1, 8);
        load_far(T1, CPU, id == op_id::rfid ? L.srr0 : L.hsrr0, 8);
        and_const(T1, T1, ~3ull);
        const u32 wide = a.tbnz(T0, 63);
        a.uxtw(T1, T1);
        a.bind(wide, a.pos());
        enter_mode();
        return result::end_after;
    }
    // sc: the System Call interrupt (core::deliver; ppc_ops.cpp op_sc), on in its mode at 0xC00.
    if (id == op_id::sc) {
        const u32 lev = (op >> 5) & 0x7f;
        if (!native_modes() || lev > 1 || (keyed && next_address(cia + 4) >> 31)) return result::end_before;
        write_back();
        full_pc(T1, next_address(cia + 4));
        far_store(a, T1, CPU, L.srr0, 8);
        a.ldr_off(T0, CPU, L.msr, 8);
        a.mov_imm(T2, SRR1_FROM_MSR);
        a.and_(T2, T2, T0);
        far_store(a, T2, CPU, L.srr1, 8);
        interrupt_msr(a, L, T0, lev ? 0 : LPCR_LPES1);
        far_load(a, T2, CPU, L.interrupts_taken, 8);
        a.add_imm(T2, T2, 1);
        far_store(a, T2, CPU, L.interrupts_taken, 8);
        a.movz(T1, 0xc00, 0);
        enter_mode();
        return result::end_after;
    }
    // The condition register's logical operations (ppc_ops.cpp): bit b of the CR is bit 3 - b % 4 of field b / 4's byte.
    if (id == op_id::crand || id == op_id::crandc || id == op_id::cror || id == op_id::crorc || id == op_id::crxor ||
        id == op_id::crnand || id == op_id::crnor || id == op_id::creqv) {
        const u32 bt = (op >> 21) & 31, ba = (op >> 16) & 31, bb = (op >> 11) & 31;
        a.ldr_off(T0, CPU, L.crf + (ba >> 2), 1);
        a.lsr_imm(T0, T0, 3 - (ba & 3), false);
        a.ldr_off(T1, CPU, L.crf + (bb >> 2), 1);
        a.lsr_imm(T1, T1, 3 - (bb & 3), false);
        switch (id) {
            case op_id::crand: a.and_(T0, T0, T1, false); break;
            case op_id::crandc: a.bic(T0, T0, T1, false); break;
            case op_id::cror: a.orr(T0, T0, T1, false); break;
            case op_id::crorc: a.orn(T0, T0, T1, false); break;
            case op_id::crxor: a.eor(T0, T0, T1, false); break;
            case op_id::crnand: a.and_(T0, T0, T1, false), a.mvn(T0, T0, false); break;
            case op_id::crnor: a.orr(T0, T0, T1, false), a.mvn(T0, T0, false); break;
            default: a.eon(T0, T0, T1, false); break; // creqv
        }
        a.ldr_off(T2, CPU, L.crf + (bt >> 2), 1);
        a.bfi(T2, T0, 3 - (bt & 3), 1, false);
        a.str_off(T2, CPU, L.crf + (bt >> 2), 1);
        return result::done;
    }
    if (id == op_id::mfmsr) {
        if (!room({rd})) return result::end_before;
        a.ldr_off(W(rd), CPU, L.msr, 8);
        return result::done;
    }
    if (id == op_id::mulhdu) {
        if (!room({rd, ra, rb})) return result::end_before;
        const u32 x = R(ra), y = R(rb);
        const u32 d = W(rd);
        a.umulh(d, x, y);
        if (rc) record(d);
        return result::done;
    }
    if (id == op_id::mulhd) {
        if (!room({rd, ra, rb})) return result::end_before;
        const u32 x = R(ra), y = R(rb);
        const u32 d = W(rd);
        a.smulh(d, x, y);
        if (rc) record(d);
        return result::done;
    }
    if (id == op_id::srawi) {
        if (!room({rd, ra})) return result::end_before;
        const u32 n = rb;
        const u32 s = R(rd);
        // CA: a negative value lost one bits.
        if (n == 0) a.mov(T1, ZR, false);
        else {
            a.tst_imm(s, (1ull << n) - 1, false);
            a.cset(T1, NE);
            a.lsr_imm(T2, s, 31, false);
            a.and_(T1, T1, T2, false);
        }
        a.asr_imm(T0, s, n, false);
        const u32 d = W(ra);
        a.sxtw(d, T0);
        set_ca(T1);
        if (rc) record(d);
        return result::done;
    }
    if (id == op_id::rlwinm || id == op_id::rlwnm || id == op_id::rlwimi) {
        const u32 mb = (op >> 6) & 31, me = (op >> 1) & 31, sh = rb;
        const u64 mask = mask64(mb + 32, me + 32);
        const bool by_rb = id == op_id::rlwnm, insert = id == op_id::rlwimi;
        if (by_rb ? !room({rd, ra, rb}) : !room({rd, ra})) return result::end_before;
        const u32 s = R(rd);
        // rotl32: the low word rotated, duplicated into the upper word.
        if (by_rb) {
            const u32 b = R(rb);
            a.neg(T0, b, false);
            a.and_imm(T0, T0, 31, false);
            a.rorv(T1, s, T0, false);
        } else {
            a.ror_imm(T1, s, (32 - sh) & 31, false);
        }
        if (mask >> 32) a.orr(T1, T1, T1, true, 0, 32);
        if (insert) {
            const u32 old = R(ra);
            and_const(T1, T1, mask);
            and_const(T2, old, ~mask);
            const u32 d = W(ra);
            a.orr(d, T1, T2);
            if (rc) record(d);
        } else {
            const u32 d = W(ra);
            and_const(d, T1, mask);
            if (rc) record(d);
        }
        return result::done;
    }
    if (id == op_id::rldicl || id == op_id::rldicr || id == op_id::rldic || id == op_id::rldimi || id == op_id::rldcl || id == op_id::rldcr) {
        const u32 sh = ((op >> 11) & 31) | ((op & 2) << 4);
        const u32 mb = ((op >> 6) & 31) | (op & 0x20);
        u64 mask;
        bool insert = false, by_rb = false;
        if (id == op_id::rldicl) mask = mask64(mb, 63);
        else if (id == op_id::rldicr) mask = mask64(0, mb);
        else if (id == op_id::rldic) mask = mask64(mb, 63 - sh);
        else if (id == op_id::rldimi) mask = mask64(mb, 63 - sh), insert = true;
        else if (id == op_id::rldcl) mask = mask64(mb, 63), by_rb = true;
        else mask = mask64(0, mb), by_rb = true;
        if (by_rb ? !room({rd, ra, rb}) : !room({rd, ra})) return result::end_before;
        const u32 s = R(rd);
        // rotl64 by sh or rB's low six bits: a right rotation by (64 - n) & 63.
        if (by_rb) {
            const u32 b = R(rb);
            a.neg(T0, b);
            a.and_imm(T0, T0, 63);
            a.rorv(T1, s, T0);
        } else {
            a.ror_imm(T1, s, (64 - sh) & 63);
        }
        if (insert) {
            const u32 old = R(ra);
            and_const(T1, T1, mask);
            and_const(T2, old, ~mask);
            const u32 d = W(ra);
            a.orr(d, T1, T2);
            if (rc) record(d);
        } else {
            const u32 d = W(ra);
            and_const(d, T1, mask);
            if (rc) record(d);
        }
        return result::done;
    }
    if (id == op_id::mfcr) {
        if (!room({rd})) return result::end_before;
        // The eight fields, a byte each, assembled: field 0 the most significant nibble.
        a.movz(T0, 0, 0, false);
        for (u32 f = 0; f < 8; ++f) {
            a.ldr_off(T1, CPU, L.crf + f, 1);
            a.bfi(T0, T1, 28 - 4 * f, 4, false);
        }
        a.uxtw(W(rd), T0);
        return result::done;
    }
    if (id == op_id::cmpi || id == op_id::cmpli || id == op_id::cmp || id == op_id::cmpl) {
        const bool l = (op >> 21) & 1;
        const bool imm = id == op_id::cmpi || id == op_id::cmpli, logical = id == op_id::cmpl || id == op_id::cmpli;
        if (imm ? !room({ra}) : !room({ra, rb})) return result::end_before;
        // One snapshot register: another field pending has its byte built first (before this
        // compare's flags).
        const u32 bf = f_crf(op);
        if (lazy_cr() && cr_pending >= 0 && cr_pending != static_cast<i32>(bf)) cr_sync();
        const u32 x = R(ra);
        if (imm) {
            const i64 v = logical ? static_cast<i64>(f_uimm(op)) : f_simm(op);
            if (v >= 0 && v < 4096) a.cmp_imm(x, static_cast<u32>(v), l);
            else if (!logical && v < 0 && v > -4096) a.cmn_imm(x, static_cast<u32>(-v), l);
            else {
                a.mov_imm(T3, static_cast<u64>(v));
                a.cmp(x, T3, l);
            }
        } else {
            a.cmp(x, R(rb), l);
        }
        if (!lazy_cr()) {
            cr_from_flags(bf, logical ? LO : LT, logical ? HI : GT);
            return result::done;
        }
        use(USE_CR + bf, true);
        cr_lazy(bf, !logical);
        return result::done;
    }
    const u32 spr = ((op >> 16) & 31) | (((op >> 11) & 31) << 5);
    if (id == op_id::mftb && (spr == 268 || spr == 269)) {
        // Free running, the machine keeps the time base live (bus::time_base): its function called
        // from native code (rule 1: a call, not an exit; it was free running's commonest end, ~15k
        // a second), the guest registers in memory over it and those in caller-saved host
        // registers let go. On the fixed clock (live_time_base off) the shared one, loaded.
        // The live time base inline where the machine gave its sources (live_tb): what
        // bus::live_time_base computes, in scratch registers, no call and nothing written back.
        // now = the anchor's machine cycles + (cntvct - its counter) * the rate (0 before it);
        // live = the shared TB + (now > the timeline ? now / 64 - timeline / 64 : 0), never below
        // what this thread read last (tb_seen, stored). Plain loads: a timeline step between them
        // reads a step ahead or behind, as the C's acquire loads can.
        if (live_time_base && free && live_tb.anchor && L.tb_seen) {
            if (!room({rd})) return result::end_before;
            a.put(0xD53BE040u | T0); // mrs T0, cntvct_el0
            a.mov_imm(T1, reinterpret_cast<u64>(live_tb.anchor));
            a.ldp(T2, T3, T1, 0); // the anchor's counter, its machine cycles
            a.subs(T0, T0, T2);
            a.csel(T0, T0, ZR, HI);
            a.mov_imm(T4, live_tb.mc_per_tick_q32);
            a.mul(T2, T0, T4);
            a.umulh(T0, T0, T4);
            a.extr(T0, T0, T2, 32);
            a.add(T0, T0, T3); // now, in machine cycles
            a.mov_imm(T1, reinterpret_cast<u64>(live_tb.timeline));
            a.ldr_off(T1, T1, 0, 8);
            load_far(T2, CPU, L.shared, 8);
            load_far(T2, T2, L.tb, 8);
            a.cmp(T0, T1);
            a.lsr_imm(T0, T0, 6);
            a.lsr_imm(T1, T1, 6);
            a.sub(T0, T0, T1);
            a.csel(T0, T0, ZR, HI);
            a.add(T0, T0, T2);
            // tb_seen lies past a scaled offset's reach (core::tb_seen ~103 KB in): its address formed.
            add_const(T4, CPU, L.tb_seen);
            a.ldr_off(T1, T4, 0, 8);
            a.cmp(T0, T1);
            a.csel(T0, T0, T1, HS);
            a.str_off(T0, T4, 0, 8);
            if (spr == 269) a.lsr_imm(W(rd), T0, 32);
            else a.mov(W(rd), T0);
            return result::done;
        }
        if (live_time_base) {
            if (!free || !L.read_tb) return result::end_before;
            calls.push_back(op);
            write_back();
            vclean();
            dirty = 0;
            for (u32 g = 0; g < 32; ++g)
                if (host[g] != 0xff && host[g] <= 8) {
                    free_regs[free_count++] = host[g];
                    host[g] = 0xff;
                    loaded &= ~(1u << g);
                }
            evicted = true; // a loop with a call does not keep its registers
            a.sub_imm(SP, SP, 16);
            a.str_off(30, SP, 0, 8);
            a.mov(0, CPU);
            a.mov_imm(D0, reinterpret_cast<u64>(L.read_tb));
            budget_out();
            call_c(1);
            budget_in();
            a.ldr_off(30, SP, 0, 8);
            a.add_imm(SP, SP, 16);
            vforget();
            d1_vbase = false;
            room({rd});
            if (spr == 269) a.lsr_imm(W(rd), 0, 32);
            else a.mov(W(rd), 0);
            return result::done;
        }
        if (!room({rd})) return result::end_before;
        load_far(T0, CPU, L.shared, 8);
        load_far(T0, T0, L.tb, 8);
        if (spr == 269) a.lsr_imm(W(rd), T0, 32);
        else a.mov(W(rd), T0);
        return result::done;
    }
    if ((id == op_id::mfspr || id == op_id::mtspr) && (spr == 8 || spr == 9)) {
        if (!room({rd})) return result::end_before;
        use(spr == 8 ? USE_LR : USE_CTR, id == op_id::mtspr);
        const u32 at = spr == 8 ? L.lr : L.ctr;
        if (id == op_id::mfspr) a.ldr_off(W(rd), CPU, at, 8);
        else a.str_off(R(rd), CPU, at, 8);
        return result::done;
    }
    if (access k; access_of(id, k)) {
        if (k.indexed ? !room({rd, ra, rb}) : !room({rd, ra})) return result::end_before;
        effective(op, k, k.update);
        if (k.store) {
            const u32 v = R(rd);
            u32 src = v;
            if (!k.rev && k.size > 1) {
                if (k.size == 2) a.rev16(T2, v);
                else if (k.size == 4) a.rev32(T2, v);
                else a.rev64(T2, v);
                src = T2;
            }
            // A byte-reversed store's bytes are the value's own little-endian order: as it is.
            note_site(index);
            a.str_reg(src, WIN, T1, k.size);
        } else {
            note_site(index);
            a.ldr_reg(T2, WIN, T1, k.size);
            // The bytes turned straight into the register, but where a sign is still to come.
            const u32 d = W(rd), to = k.sign ? T2 : d;
            const bool turned = !k.rev && k.size > 1;
            if (turned) {
                if (k.size == 2) a.rev16(to, T2);
                else if (k.size == 4) a.rev32(to, T2);
                else a.rev64(to, T2);
            }
            if (k.sign && k.size == 2) a.sxth(d, T2);
            else if (k.sign && k.size == 4) a.sxtw(d, T2);
            else if (!turned) a.mov(d, T2);
        }
        if (k.update) a.mov(W(ra), T0);
        return result::done;
    }
    if (L.guards) {
        const result r = emit_fp(op, name, id, index);
        if (r != result::end_before || fp_named(id)) return r;
        const result v = emit_vmx(op, name, id, index);
        if (v != result::end_before) return v;
    }
    // hostcall (HOST_CALL): the machine's call from native code, as the x86 tiers call h_hypercall
    // for 0F FF; then on to the pc it set, as bclr goes on to LR. The guest registers to memory
    // first (the call reads and may write them); its cycles off the budget in the run state. Where
    // the machine has none, out to the interpreter at it, which stops there.
    if (id == op_id::hostcall) {
        if (has_follow) return result::end_before; // the trace builder ends a segment at it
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
        a.sub_imm(SP, SP, 16);
        a.str_off(30, SP, 0, 8);
        a.mrs_fpcr(T0);
        a.str_off(T0, SP, 8, 8);
        a.and_imm(T1, T0, ~(3ull << 22));
        a.msr_fpcr(T1);
        calls.push_back(op);
        a.mov(0, CPU);
        a.mov_imm(1, op);
        a.mov_imm(2, cia);
        a.add_imm(3, RS, L.rs_budget);
        a.mov(4, RS);
        a.mov_imm(D0, reinterpret_cast<u64>(&host_call_from_native));
        budget_out();
        call_c(3);
        budget_in();
        a.ldr_off(T0, SP, 8, 8);
        a.msr_fpcr(T0);
        a.ldr_off(30, SP, 0, 8);
        a.add_imm(SP, SP, 16);
        vforget();
        d1_vbase = false;
        const u32 ran = a.cbnz(0, 0, true);
        refund(index - 1); // the hostcall, for the interpreter
        a.mov_imm(T0, L.exit_interp);
        a.str_off(T0, RS, L.rs_exit, 1);
        leave();
        a.bind(ran, a.pos());
        go_on_in();
        a.ldr_off(D0, CPU, L.pc, 8);
        dispatch_reg(sf);
        return result::end_after;
    }
    // Branches end the block.
    if (id == op_id::b || id == op_id::bc || id == op_id::bclr || id == op_id::bcctr) {
        const bool lk = op & 1, aa = op & 2;
        const u64 next = next_address(cia + 4);
        u64 target = 0;
        if (id == op_id::b) {
            const u64 li = static_cast<u64>(static_cast<i64>(static_cast<i32>((op & 0x03fffffc) << 6) >> 6));
            target = next_address(aa ? li : cia + li);
        } else if (id == op_id::bc) {
            const u64 bd = static_cast<u64>(static_cast<i64>(static_cast<i16>(op & 0xfffc)));
            target = next_address(aa ? bd : cia + bd);
        }
        if ((next >> 32) || (target >> 32)) return result::end_before;
        const u32 bo = (op >> 21) & 31, bi = (op >> 16) & 31;
        const u32 kind = id == op_id::b ? 3 : id == op_id::bc ? 0 : id == op_id::bclr ? 1 : 2;
        if (kind == 2 && !(bo & 4)) return result::end_before;
        // Keyed code (as ppc_x64.cpp's): left to the cached interpreter where an address written would need more than the
        // PC's key over a low word (one from 2 GB up), an absolute branch inside a trace, a conditional one to an absolute
        // address (which has no key), and a conditional or counted one that links.
        if (keyed && ((aa && (has_follow || target >> 31)) || next >> 31)) return result::end_before;
        if (keyed && ((kind == 0 && aa) || (lk && kind != 3 && (!(bo & 0x10) || (kind != 2 && !(bo & 4)))))) return result::end_before;
        // In a trace: the branch to the next segment (taken or not), or the loop's back edge. The
        // trace was built to match; where it does not, native code ends before the branch.
        // The loop's close: a branch to the start, or an unconditional return expected there.
        const bool back = loop_back && !has_follow && !lk && !(keyed && aa) &&
                          (((kind == 0 || kind == 3) && target == trace_start) || (kind == 1 && (bo & 0x14) == 0x14 && !keyed));
        if (has_follow) {
            const bool ok = kind == 3 ? follow_ea == target
                            : kind == 0 ? !lk && (follow_ea == target || follow_ea == next)
                            : kind == 1 ? !lk && (bo & 0x14) == 0x14
                                        : false;
            if (!ok) return result::end_before;
        }
        const bool trace_branch = has_follow || back;
        if (!trace_branch) write_back();
        else {
            // A trace's branch: the FPRs and VRs the cache holds dirty to memory here, on the way
            // both sides take, not on the side exit only. CoD2's screen-bounds loop (0x8238BF30:
            // fmr f0,f2; fcmpu cr6,f26,f0; bc) culled the courtyard by the truck in ~75% of frames
            // when f0 was stored only on the side exit, though the code emitted for both looks
            // equivalent (X360_NIGHT_2026-12-07.md; the cause not found). XBOX360_JIT_BRANCH_DIRTY=1:
            // as before, to look for it.
            static const bool dirty_exits = test_env("XBOX360_JIT_BRANCH_DIRTY") != nullptr;
            if (!dirty_exits) vclean();
        }
        if (kind == 3) {
            if (lk) full_pc(T0, next), a.str_off(T0, CPU, L.lr, 8);
            if (back) {
                back_edge();
                return result::end_after;
            }
            if (has_follow) return result::follow;
            dispatch(target, true, aa);
            return result::end_after;
        }
        const bool use_ctr = kind != 2 && !(bo & 4);
        const bool cond_always = bo & 0x10, cond_set = bo & 8;
        if (!cond_always) use(USE_CR + (bi >> 2), false);
        if (use_ctr) use(USE_CTR, false), use(USE_CTR, true);
        if (lk) use(USE_LR, true);
        // The dynamic target first (bclr reads LR before LK writes it), into T3.
        if (kind == 1 || kind == 2) {
            use(kind == 1 ? USE_LR : USE_CTR, false);
            a.ldr_off(T3, CPU, kind == 1 ? L.lr : L.ctr, 8);
            a.and_imm(T3, T3, ~3ull);
            if (!sf) a.uxtw(T3, T3);
        }
        // How the branch decides (rule 1, the host's own flags and bit tests). A bc to a fixed target
        // on one CR bit, no CTR: on the compare's NZCV where it still holds that field (one b.cond),
        // else on the bit of the CR byte (ldrb, tbz/tbnz). Otherwise taken = ctr_ok & cond_ok into
        // T0, and cbz/cbnz on it.
        // A field still pending from a compare further up (the console's compilers put other work between the two): on its
        // flags in CRSNAP, one bit of them where that decides (equal; below), else NZCV set from them again. It stays pending.
        bool fused = !cond_always && !use_ctr && pending_flags == static_cast<i32>(bi >> 2) && (bi & 3) != 3;
        const bool kept = !fused && !cond_always && !use_ctr && cr_pending == static_cast<i32>(bi >> 2) && (bi & 3) != 3 && !cr_as_was();
        bool on_flags = false, on_bit = false, set_when = cond_set;
        cond fcond = AL;
        u32 bit = 3 - (bi & 3), bit_in = T2;
        const bool kept_bit = kept && kind == 0 && ((bi & 3) == 2 || ((bi & 3) == 0 && !cr_pending_signed));
        if (kept && !kept_bit) a.msr_nzcv(CRSNAP), fused = true;
        if (fused) {
            if (kept) flags_lt = cr_pending_signed ? LT : LO, flags_gt = cr_pending_signed ? GT : HI;
            fcond = (bi & 3) == 0 ? flags_lt : (bi & 3) == 1 ? flags_gt : EQ;
            if (!cond_set) fcond = invert(fcond);
        }
        if (kind == 0 && fused) on_flags = true, ++flag_branches;
        else if (kept_bit) { // Z, or no carry
            on_bit = true, ++flag_branches;
            bit_in = CRSNAP, bit = (bi & 3) == 2 ? 30 : 29;
            if ((bi & 3) == 0) set_when = !cond_set;
        }
        else if (kind == 0 && !cond_always && !use_ctr) {
            on_bit = true, ++bit_branches;
            cr_ready(bi >> 2);
            a.ldr_off(T2, CPU, L.crf + (bi >> 2), 1);
        } else if (!cond_always || use_ctr) ++reg_branches;
        // Where the branch goes when `taken` is as asked.
        const auto branch_if = [&](bool taken) -> u32 {
            if (on_flags) return a.b_cond(taken ? fcond : invert(fcond));
            if (on_bit) return taken == set_when ? a.tbnz(bit_in, bit) : a.tbz(bit_in, bit);
            return taken ? a.cbnz(T0) : a.cbz(T0);
        };
        // A branch always taken that ends the block (an unconditional blr or bctr, a bc "always"):
        // straight out to its target, no condition formed and no fall-through (2026-12-12; it had
        // been taken = 1, cbnz, and a dispatch to the next address no path reached).
        const bool always_out = cond_always && !use_ctr && !has_follow && !back;
        if (!on_flags && !on_bit && !always_out) a.movz(T0, 1, 0, false);
        if (use_ctr) {
            a.ldr_off(T1, CPU, L.ctr, 8);
            a.sub_imm(T1, T1, 1);
            a.str_off(T1, CPU, L.ctr, 8);
            a.cmp_imm(T1, 0, sf);
            a.cset(T0, (bo & 2) ? EQ : NE);
        }
        if (on_flags || on_bit) {
            // Decided at the branch below.
        } else if (fused) {
            // The compare's flags, still in NZCV (cr_from_flags): one cset, no CR byte read.
            a.cset(T0, fcond);
        } else if (!cond_always) {
            cr_ready(bi >> 2);
            a.ldr_off(T1, CPU, L.crf + (bi >> 2), 1);
            a.lsr_imm(T1, T1, 3 - (bi & 3), false);
            a.and_imm(T1, T1, 1, false);
            if (!cond_set) a.eor_imm(T1, T1, 1, false);
            a.and_(T0, T0, T1, false);
        }
        if (lk) full_pc(T1, next), a.str_off(T1, CPU, L.lr, 8);
        if (back && kind == 1) {
            // Round again where LR is the start, else out to LR.
            a.mov_imm(T1, trace_start);
            a.cmp(T3, T1);
            const u32 out = a.b_cond(NE);
            back_edge();
            a.bind(out, a.pos());
            write_back();
            a.mov(D0, T3);
            dispatch_reg(sf);
            return result::end_after;
        }
        if (has_follow && kind == 1) {
            // A return the trace expects: on where LR is that address, else out to LR.
            a.mov_imm(T1, follow_ea);
            a.cmp(T3, T1);
            aside(a.b_cond(NE), [&] {
                write_back();
                a.mov(D0, T3);
                dispatch_reg(sf);
            });
            return result::follow;
        }
        if (has_follow) {
            // On the side the trace follows; out on the other.
            const bool taken = follow_ea == target;
            aside(branch_if(!taken), [&] {
                write_back();
                dispatch(taken ? next : target, true);
            });
            return result::follow;
        }
        if (back) {
            const u32 out = branch_if(false);
            back_edge();
            a.bind(out, a.pos());
            write_back();
            dispatch(next, true);
            return result::end_after;
        }
        if (always_out) {
            if (kind == 0) dispatch(target, true);
            else {
                a.mov(D0, T3);
                dispatch_reg(sf);
            }
            return result::end_after;
        }
        const u32 to_taken = branch_if(true);
        dispatch(next, true);
        a.bind(to_taken, a.pos());
        if (kind == 0) dispatch(target, true);
        else {
            a.mov(D0, T3);
            dispatch_reg(sf);
        }
        return result::end_after;
    }
    return result::end_before;
}
