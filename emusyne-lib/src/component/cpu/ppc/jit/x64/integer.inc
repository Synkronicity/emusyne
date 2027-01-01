    // ---- Integer arithmetic ----
    // rA (or its complement) + rB (or a constant) + a carry in (0, 1, or 2: CA), CA from it in the mode's width.
    void add_carry(u32 rd, u32 ra, bool invert, int rb, i64 imm, int carry_in, bool rc) {
        const u8 x = use(ra), y = rb >= 0 ? use(static_cast<u32>(rb)) : NOREG;
        const u8 c = carry_in == 2 ? use(CA) : NOREG;
        const u8 ca = def(CA, true);
        if (invert && carry_in == 1) {
            // rB - rA: no borrow is the carry.
            if (y != NOREG) a.mov(true, RAX, y);
            else a.mov_imm(RAX, static_cast<u64>(imm));
            a.alu(CMP, sf, RAX, x);
            a.setcc(CC_AE, RCX);
            a.alu(SUB, true, RAX, x);
        } else if (carry_in == 0 && !invert) {
            if (y != NOREG) a.lea(true, RAX, at(x, y, 0, 0));
            else a.lea(true, RAX, at(x, static_cast<u32>(imm)));
            if (y == NOREG && !imm) a.mov_imm(RCX, 0);
            else a.alu(CMP, sf, RAX, x), a.setcc(CC_B, RCX);
        } else {
            a.mov(true, RAX, x);
            if (invert) a.not_(true, RAX);
            const auto with_carry = [&](bool w, u8 to) {
                a.bt(false, c, 0);
                if (y != NOREG) a.alu(ADC, w, to, y);
                else a.alui(ADC, w, to, static_cast<i32>(imm));
            };
            if (!sf) {
                a.mov(false, RDX, RAX);
                with_carry(false, RDX);
                a.setcc(CC_B, RCX);
                with_carry(true, RAX);
            } else {
                with_carry(true, RAX);
                a.setcc(CC_B, RCX);
            }
        }
        a.movzx8(ca, RCX);
        a.mov(true, def(rd), RAX);
        if (rc) record(rd);
    }

    // d &= m.
    void and_constant(u8 d, u64 m) {
        if (m == ~0ull) return;
        if (m == 0xffffffffull) a.mov(false, d, d);
        else if (!(m >> 32)) a.alui(AND, false, d, static_cast<i32>(m));
        else if (fits32(static_cast<i64>(m))) a.alui(AND, true, d, static_cast<i32>(m));
        else if (std::countr_one(m) == 64 - std::countl_zero(m)) { // its low bits
            const u32 k = static_cast<u32>(std::countl_zero(m));
            a.shi(SHL, true, d, k), a.shi(SHR, true, d, k);
        } else a.mov_imm(RCX, m), a.alu(AND, true, d, RCX);
    }

    result rotate(u32 op, op_id id, bool rc) {
        const u32 rs = f_rd(op), ra = f_ra(op), rb = f_rb(op);
        if (id == op_id::rlwinm || id == op_id::rlwnm || id == op_id::rlwimi) {
            const u32 sh = rb, mb = (op >> 6) & 31, me = (op >> 1) & 31;
            const u64 m = mask64(mb + 32, me + 32);
            const u32 m32 = static_cast<u32>(m);
            const bool wraps = mb > me, by_register = id == op_id::rlwnm;
            if (id == op_id::rlwinm && is_known(rs)) {
                const u64 low = std::rotl(static_cast<u32>(s.value[rs]), static_cast<int>(sh));
                touch(rs), set_known(ra, (low | low << 32) & m);
            } else if (id == op_id::rlwinm && !wraps) {
                const u8 x = use(rs), d = def(ra, true);
                if (m32 == ~0u) {
                    if (sh) a.rorx(false, d, x, 32 - sh);
                    else a.mov(false, d, x);
                } else if (sh && m32 != ~0u << sh && m32 != ~0u >> (32 - sh)) a.rorx(false, d, x, 32 - sh), a.alui(AND, false, d, static_cast<i32>(m32));
                else {
                    if (d != x) a.mov(false, d, x);
                    if (!sh) a.alui(AND, false, d, static_cast<i32>(m32));
                    else if (m32 == ~0u << sh) a.shi(SHL, false, d, sh);
                    else a.shi(SHR, false, d, 32 - sh);
                }
            } else {
                const u8 x = use(rs);
                if (by_register) a.mov(false, RCX, use(rb)), a.mov(false, RAX, x), a.shcl(ROL, false, RAX);
                else if (sh) a.rorx(false, RAX, x, 32 - sh);
                else a.mov(false, RAX, x);
                if (wraps) a.mov(false, RCX, RAX), a.shi(SHL, true, RCX, 32), a.alu(OR, true, RAX, RCX);
                if (id == op_id::rlwimi) {
                    // rA's bits outside the mask: rA ^ ((rA ^ the rotate) & the mask).
                    const u8 y = use(ra);
                    const bool zero = upper(ra) && !wraps;
                    a.alu(XOR, wraps, RAX, y);
                    and_constant(RAX, m);
                    a.alu(XOR, true, def(ra, zero), RAX);
                } else {
                    and_constant(RAX, m);
                    a.mov(true, def(ra, !wraps), RAX);
                }
            }
        } else {
            const u32 sh = rb | ((op & 2) << 4), mb = ((op >> 6) & 31) | (op & 0x20);
            const bool by_register = id == op_id::rldcl || id == op_id::rldcr;
            const u64 m = id == op_id::rldicl || id == op_id::rldcl   ? mask64(mb, 63)
                          : id == op_id::rldicr || id == op_id::rldcr ? mask64(0, mb)
                                                                      : mask64(mb, 63 - sh);
            if (!by_register && id != op_id::rldimi && is_known(rs)) {
                touch(rs), set_known(ra, std::rotl(s.value[rs], static_cast<int>(sh)) & m);
            } else if (id == op_id::rldimi) {
                const u8 x = use(rs), y = use(ra);
                if (sh) a.rorx(true, RAX, x, 64 - sh);
                else a.mov(true, RAX, x);
                a.alu(XOR, true, RAX, y);
                and_constant(RAX, m);
                a.alu(XOR, true, def(ra), RAX);
            } else if (by_register) {
                a.mov(false, RCX, use(rb)), a.mov(true, RAX, use(rs)), a.shcl(ROL, true, RAX);
                and_constant(RAX, m);
                a.mov(true, def(ra, !(m >> 32)), RAX);
            } else {
                const u8 x = use(rs), d = def(ra, !(m >> 32));
                if (sh && m == ~0ull << sh) {
                    if (d != x) a.mov(true, d, x);
                    a.shi(SHL, true, d, sh);
                } else if (sh && m == ~0ull >> (64 - sh)) {
                    if (d != x) a.mov(true, d, x);
                    a.shi(SHR, true, d, 64 - sh);
                } else if (!sh && m == 0xffffffffull) a.mov(false, d, x);
                else {
                    if (sh) a.rorx(true, d, x, 64 - sh);
                    else if (d != x) a.mov(true, d, x);
                    and_constant(d, m);
                }
            }
        }
        if (rc) record(ra);
        return result::done;
    }

    result shift(u32 op, op_id id, bool rc) {
        const u32 rs = f_rd(op), ra = f_ra(op), rb = f_rb(op);
        switch (id) {
            case op_id::slw: {
                const u8 x = use(rs), c = use(rb), d = def(ra, true);
                a.shlx(true, d, x, c), a.mov(false, d, d); // a count past 31 leaves nothing in the low word
                break;
            }
            case op_id::srw: {
                const u8 x = use(rs), c = use(rb);
                a.mov(false, RAX, x);
                a.shrx(true, def(ra, true), RAX, c);
                break;
            }
            case op_id::sld:
            case op_id::srd: {
                const u8 x = use(rs), c = use(rb);
                if (id == op_id::sld) a.shlx(true, RAX, x, c);
                else a.shrx(true, RAX, x, c);
                a.mov_imm(RCX, 0);
                a.testi(false, c, 64);
                a.cmov(CC_NE, true, RAX, RCX);
                a.mov(true, def(ra), RAX);
                break;
            }
            case op_id::sraw: {
                const u8 x = use(rs), c = use(rb), ca = def(CA, true);
                a.movsxd(RAX, x);
                a.sarx(true, RDX, RAX, c); // (a count past 31: all sign)
                a.shlx(true, RCX, RDX, c);
                a.alu(CMP, true, RCX, RAX); // a one bit lost
                a.setcc(CC_NE, RCX), a.movzx8(RCX, RCX);
                a.shi(SHR, true, RAX, 63), a.alu(AND, false, RCX, RAX);
                a.mov(false, ca, RCX);
                a.mov(true, def(ra), RDX);
                break;
            }
            case op_id::srad: { // (a count past 63: all sign, and a one bit lost where negative)
                const u8 x = use(rs), c = use(rb), ca = def(CA, true);
                a.mov(true, RAX, x);
                a.mov(true, RCX, RAX), a.shi(SAR, true, RCX, 63);
                a.sarx(true, RDX, RAX, c);
                a.testi(false, c, 64), a.cmov(CC_NE, true, RDX, RCX);
                a.shlx(true, RCX, RDX, c);
                a.alu(CMP, true, RCX, RAX);
                a.setcc(CC_NE, RCX), a.movzx8(RCX, RCX);
                a.bt(false, c, 6), a.alui(ADC, false, RCX, 0);
                a.neg(false, RCX), a.shi(SHR, false, RCX, 31); // any: 1
                a.shi(SHR, true, RAX, 63), a.alu(AND, false, RCX, RAX);
                a.mov(false, ca, RCX);
                a.mov(true, def(ra), RDX);
                break;
            }
            case op_id::srawi: {
                const u32 c = rb;
                const u8 x = use(rs);
                if (!c) set_known(CA, 0);
                else {
                    const u8 ca = def(CA, true);
                    a.mov(false, RCX, x);
                    a.alui(AND, false, RCX, static_cast<i32>(0x80000000u | ((1u << c) - 1)));
                    a.alui(CMP, false, RCX, INT32_MIN); // negative, and a one bit lost
                    a.setcc(CC_A, RCX), a.movzx8(ca, RCX);
                }
                const u8 d = def(ra);
                a.movsxd(d, x);
                if (c) a.shi(SAR, true, d, c);
                break;
            }
            case op_id::sradi: {
                const u32 c = rb | ((op & 2) << 4);
                const u8 x = use(rs);
                if (!c) {
                    set_known(CA, 0);
                    copy(ra, rs);
                    break;
                }
                const u8 ca = def(CA, true);
                a.mov(true, RAX, x), a.shi(SAR, true, RAX, c);
                a.mov(true, RCX, RAX), a.shi(SHL, true, RCX, c);
                a.alu(CMP, true, RCX, x);
                a.setcc(CC_NE, RCX), a.movzx8(RCX, RCX);
                a.mov(true, RDX, x), a.shi(SHR, true, RDX, 63), a.alu(AND, false, RCX, RDX);
                a.mov(false, ca, RCX);
                a.mov(true, def(ra), RAX);
                break;
            }
            default: return result::end_before;
        }
        if (rc) record(ra);
        return result::done;
    }

    result divide(u32 op, op_id id, bool rc) {
        const u32 rd = f_rd(op), ra = f_ra(op), rb = f_rb(op);
        const bool word = id == op_id::divw || id == op_id::divwu, sign = id == op_id::divw || id == op_id::divd;
        const u8 x = use(ra), y = use(rb);
        const bool w = !word;
        a.mov(w, RAX, x), a.mov(w, RCX, y);
        // Book I's undefined cases (by zero, the most negative by -1) give 0.
        a.test(w, RCX, RCX);
        const u32 by_zero = a.jcc8(CC_E);
        if (sign) {
            a.alui(CMP, w, RCX, -1);
            const u32 by_minus_one = a.jcc8(CC_E);
            a.cdq(w), a.muldiv(7, w, RCX);
            const u32 done = a.jmp8();
            a.bind8(by_minus_one);
            a.neg(w, RAX);
            const u32 fits = a.jcc8(CC_NO);
            a.bind8(by_zero);
            a.mov_imm(RAX, 0);
            a.bind8(done), a.bind8(fits);
        } else {
            a.mov_imm(RDX, 0), a.muldiv(6, w, RCX);
            const u32 done = a.jmp8();
            a.bind8(by_zero);
            a.mov_imm(RAX, 0);
            a.bind8(done);
        }
        a.mov(w, def(rd, word), RAX);
        if (rc) record(rd);
        return result::done;
    }

    result logical(u32 op, op_id id, bool rc) {
        const u32 rs = f_rd(op), ra = f_ra(op), rb = f_rb(op);
        const auto fold = [&](u64 p, u64 q) -> u64 {
            switch (id) {
                case op_id::and_: return p & q;
                case op_id::andc: return p & ~q;
                case op_id::or_: return p | q;
                case op_id::orc: return p | ~q;
                case op_id::xor_: return p ^ q;
                case op_id::nand: return ~(p & q);
                case op_id::nor: return ~(p | q);
                default: return ~(p ^ q);
            }
        };
        const bool copies = rs == rb && (id == op_id::and_ || id == op_id::or_);
        if (copies) copy(ra, rs);
        else if (rs == rb && (id == op_id::xor_ || id == op_id::andc)) set_known(ra, 0);
        else if (rs == rb && (id == op_id::eqv || id == op_id::orc)) set_known(ra, ~0ull);
        else if (is_known(rs) && is_known(rb)) touch(rs), touch(rb), set_known(ra, fold(s.value[rs], s.value[rb]));
        else if (rs == rb) { // nand, nor
            const u8 x = use(rs), d = def(ra);
            if (d != x) a.mov(true, d, x);
            a.not_(true, d);
        } else {
            const u8 x = use(rs), y = use(rb);
            const bool zx = upper(rs), zy = upper(rb);
            const bool is_and = id == op_id::and_ || id == op_id::nand, is_or = id == op_id::or_ || id == op_id::nor;
            const bool zero = id == op_id::and_ ? zx || zy : id == op_id::andc ? zx : (id == op_id::or_ || id == op_id::xor_) && zx && zy;
            if (id == op_id::andc) {
                a.andn(true, def(ra, zero), y, x);
            } else if (id == op_id::orc) {
                a.mov(true, RAX, y), a.not_(true, RAX), a.alu(OR, true, RAX, x);
                a.mov(true, def(ra), RAX);
            } else {
                const alu_op o = is_and ? AND : is_or ? OR : XOR;
                const u8 d = def(ra, zero);
                if (d == y) a.alu(o, true, d, x);
                else {
                    if (d != x) a.mov(true, d, x);
                    a.alu(o, true, d, y);
                }
                if (id == op_id::nand || id == op_id::nor || id == op_id::eqv) a.not_(true, d);
            }
        }
        if (rc) record(ra);
        return result::done;
    }

    result logical_immediate(u32 op, op_id id) {
        const u32 rs = f_rd(op), ra = f_ra(op);
        const bool shifted = id == op_id::andis_rc || id == op_id::oris || id == op_id::xoris;
        const u64 imm = shifted ? static_cast<u64>(op & 0xffff) << 16 : op & 0xffff;
        const bool is_and = id == op_id::andi_rc || id == op_id::andis_rc, is_or = id == op_id::ori || id == op_id::oris;
        if (is_known(rs)) {
            const u64 v = s.value[rs];
            touch(rs), set_known(ra, is_and ? v & imm : is_or ? v | imm : v ^ imm);
        } else if (is_and) {
            const u8 x = use(rs), d = def(ra, true);
            if (d != x) a.mov(false, d, x);
            a.alui(AND, false, d, static_cast<i32>(imm));
        } else if (!imm) copy(ra, rs);
        else {
            const bool zero = upper(rs);
            const u8 x = use(rs), d = def(ra, zero);
            const alu_op o = is_or ? OR : XOR;
            if (d != x) a.mov(true, d, x);
            if (fits32(static_cast<i64>(imm))) a.alui(o, true, d, static_cast<i32>(imm));
            else a.mov_imm(RAX, imm), a.alu(o, true, d, RAX);
        }
        if (is_and) record(ra);
        return result::done;
    }

    // ---- The condition register's instructions ----
    result cr_logical(u32 op, op_id id) {
        const u32 bt = f_rd(op), ba = f_ra(op), bb = f_rb(op);
        const mem to = crf_at(bt >> 2);
        const u8 m = static_cast<u8>(8 >> (bt & 3));
        settle(1u << (bt >> 2));
        if (ba == bb && (id == op_id::crxor || id == op_id::crandc)) return a.alui8(AND, to, static_cast<u8>(~m & 0xf)), result::done;
        if (ba == bb && (id == op_id::creqv || id == op_id::crorc)) return a.alui8(OR, to, m), result::done;
        settle(1u << (ba >> 2) | 1u << (bb >> 2));
        const auto load = [&](u8 r, u32 b) {
            a.movzx8(r, crf_at(b >> 2));
            if ((b & 3) != 3) a.shi(SHR, false, r, 3 - (b & 3));
        };
        load(RAX, ba), load(RCX, bb);
        if (id == op_id::crandc || id == op_id::crorc) a.not_(false, RCX);
        const bool is_and = id == op_id::crand || id == op_id::crandc || id == op_id::crnand;
        const bool is_or = id == op_id::cror || id == op_id::crorc || id == op_id::crnor;
        a.alu(is_and ? AND : is_or ? OR : XOR, false, RAX, RCX);
        if (id == op_id::crnand || id == op_id::crnor || id == op_id::creqv) a.not_(false, RAX);
        a.alui(AND, false, RAX, 1);
        if ((bt & 3) != 3) a.shi(SHL, false, RAX, 3 - (bt & 3));
        a.alui8(AND, to, static_cast<u8>(~m & 0xf));
        a.op(0, 0, 0x08, false, RAX, to, 0, true);
        return result::done;
    }

    // ---- Special registers ----
    result special_register(u32 op, bool write) {
        const u32 rd = f_rd(op), number = f_ra(op) | f_rb(op) << 5;
        if (number == 8 || number == 9) {
            const u32 k = number == 8 ? LR : CTR;
            if (write) copy(k, rd);
            else copy(rd, k);
            return result::done;
        }
        if (number == 1) {
            if (write) {
                settle(0xff); // a pending field's SO is XER's now
                unbind_key(CA), s.dirty &= ~bit(CA), s.known &= ~bit(CA);
                a.store(false, at(CPU, L.xer), use(rd));
                return result::done;
            }
            if (s.dirty & bit(CA)) {
                if (is_known(CA)) store_known(CA, s.value[CA]);
                else store_key(CA, s.host[CA]), unbind_key(CA);
                s.dirty &= ~bit(CA);
            }
            a.mov(false, def(rd, true), at(CPU, L.xer));
            return result::done;
        }
        // Those that are only storage, read or written; DEC and PVR read.
        struct row { u32 spr, off, size; bool write; };
        const row rows[] = {
            {18, L.dsisr, 8, true},     {19, L.dar, 8, true},        {22, L.dec, 4, false},       {26, L.srr0, 8, true},
            {27, L.srr1, 8, true},      {272, L.sprg, 8, true},      {273, L.sprg + 8, 8, true},  {274, L.sprg + 16, 8, true},
            {275, L.sprg + 24, 8, true}, {287, L.pvr, 4, false},     {304, L.hsprg, 8, true},     {305, L.hsprg + 8, 8, true},
            {314, L.hsrr0, 8, true},    {315, L.hsrr1, 8, true},
        };
        if (number == 22 && live_time_base) return result::end_before;
        if (number >= 946 && number <= 951 && L.tlb_access) {
            if (write && (number == 947 || number == 948)) return result::end_before;
            const mem m = at(CPU, L.tlb_access + 8 * (number - 946));
            if (write) a.store(true, m, use(rd));
            else a.mov(true, def(rd), m);
            return result::done;
        }
        if (!write) {
            u32 off = ~0u;
            if (number == 1008 || number == 1009 || number == 1012 || number == 1017)
                off = L.sh_hid == ~0u ? ~0u : L.sh_hid + 8 * (number == 1008 ? 0 : number == 1009 ? 1 : number == 1012 ? 4 : 6);
            else if (number == 318) off = L.sh_lpcr;
            else if (number == 319) off = L.sh_lpidr;
            else if (number == 921) off = L.sh_tscr;
            else if (number == 922) off = L.sh_ttr;
            if (off != ~0u) {
                a.mov(true, RAX, at(CPU, L.shared));
                a.mov(true, def(rd), at(RAX, off));
                return result::done;
            }
        }
        for (const row &r : rows) {
            if (r.spr != number || !r.off) continue;
            if (write && !r.write) return result::end_before;
            if (write) a.store(true, at(CPU, r.off), use(rd));
            else a.mov(r.size == 8, def(rd, r.size == 4), at(CPU, r.off));
            return result::done;
        }
        return result::end_before;
    }

    // ---- Branches ----
    result branch(u32 op, op_id id) {
        const bool lk = op & 1, aa = op & 2;
        const auto wrap = [&](u64 x) { return sf ? x : (x & 0xffffffffull); };
        const u64 next = wrap(cia + 4);
        u64 target = 0;
        if (id == op_id::b) {
            const u64 li = static_cast<u64>(static_cast<i64>(static_cast<i32>((op & 0x03fffffc) << 6) >> 6));
            target = wrap(aa ? li : cia + li);
        } else if (id == op_id::bc) {
            const u64 bd = static_cast<u64>(static_cast<i64>(static_cast<i16>(op & 0xfffc)));
            target = wrap(aa ? bd : cia + bd);
        }
        if ((next >> 32) || (target >> 32)) return result::end_before;
        const u32 bo = (op >> 21) & 31, bi = (op >> 16) & 31;
        enum { BC, BCLR, BCCTR, B } kind = id == op_id::b ? B : id == op_id::bc ? BC : id == op_id::bclr ? BCLR : BCCTR;
        if (kind == BCCTR && !(bo & 4)) return result::end_before;
        if (t.keyed && ((aa && (has_follow || target >> 31)) || next >> 31)) return result::end_before;
        const bool back = loop_back && !has_follow && !lk && !(t.keyed && aa) &&
                          (((kind == BC || kind == B) && target == trace_start) || (kind == BCLR && (bo & 0x14) == 0x14 && !t.keyed));
        if (has_follow) {
            const bool ok = kind == B    ? follow_ea == target
                            : kind == BC ? !lk && (follow_ea == target || follow_ea == next)
                                         : kind == BCLR && !lk && (bo & 0x14) == 0x14;
            if (!ok) return result::end_before;
        }
        if (kind == B) {
            if (lk) set_link(next);
            if (region) return go_on(t.flow[seg].taken, target), result::end_after;
            if (lk && target != next) called(next);
            if (back) return result::back;
            if (has_follow) return result::follow;
            exit_to(target, aa);
            return result::end_after;
        }
        const bool use_ctr = kind != BCCTR && !(bo & 4), conditional = !(bo & 0x10);
        // Left to the cached interpreter in keyed code: a conditional branch to an absolute address (which has no key), and one
        // that links (set_link changes the flags the condition may be in).
        if (t.keyed && ((kind == BC && aa) || (lk && (use_ctr || conditional)))) return result::end_before;
        const bool want_set = bo & 8;
        if (use_ctr) {
            const u8 c = use(CTR);
            a.alui(SUB, true, def(CTR), 1);
            (void)c;
        }
        if (conditional) ready(s.cr[bi >> 2]);
        // A return of a callee folded into the region: to the block after its call, whatever LR says (nothing there writes it).
        const i32 back_to = region && kind == BCLR && !lk ? there(t.flow[seg].taken) : -1;
        // The address a bclr or bcctr goes to, into rdx (before LK writes LR); known where LR is a constant.
        bool constant_target = false;
        if (back_to >= 0) target = t.segments[static_cast<size_t>(back_to)].ea, constant_target = true;
        else if (kind == BCLR || kind == BCCTR) {
            const u32 k = kind == BCLR ? LR : CTR;
            if (is_known(k)) {
                touch(k);
                target = wrap(s.value[k] & ~3ull);
                constant_target = !(target >> 32);
            }
            if (constant_target && t.keyed) a.mov_imm(RDX, target), constant_target = false; // (a full address: no key of the PC's)
            else if (!constant_target) a.mov(sf, RDX, rm(k)), a.alui(AND, sf, RDX, -4);
        } else constant_target = true;
        if (lk) set_link(next);
        // (One that calls only where its condition holds: not noted.)
        if (lk && !use_ctr && !conditional && !(constant_target && target == next) && !region) called(next);
        const bool returns = kind == BCLR && !lk;
        if (returns && constant_target) came_back(target);

        // Jumps to l where the branch is (or is not) taken.
        const auto jump_if = [&](bool taken, label &l) {
            const auto counter = [&](bool goes, label &to) {
                a.test(sf, s.host[CTR], s.host[CTR]);
                const u8 passes = (bo & 2) ? CC_E : CC_NE;
                a.jcc(goes ? passes : inverse(passes), to);
            };
            if (!use_ctr && !conditional) {
                if (taken) a.jmp(l);
                return;
            }
            if (taken && use_ctr && conditional) {
                label &stays = make_label();
                counter(false, stays);
                jump_bit(bi, want_set, l);
                a.bind(stays);
                return;
            }
            if (use_ctr) counter(taken, l);
            if (conditional) jump_bit(bi, want_set == taken, l);
        };
        // What the CR field is on the side a jump took or left.
        const auto learn = [&](state &st, bool taken) {
            field &c = st.cr[bi >> 2];
            if (use_ctr || !conditional || (bi & 3) == 3 || taken != want_set) return;
            if (c.kind == field::CMP) c = {field::VAL, static_cast<u8>(8 >> (bi & 3))};
        };
        const bool expected = returns && !use_ctr && !conditional && !has_follow && t.return_to != ~0ull;
        const auto go = [this, returns, expected](bool is_constant, u64 to) {
            write_back();
            if (is_constant) return dispatch(to);
            if (returns && s.calls_n) {
                // Out of a callee the trace followed a call into: back to that caller, most likely.
                const u64 caller = s.calls[s.calls_n - 1].ea;
                --s.calls_n;
                a.mov_imm(RAX, caller), a.alu(CMP, true, RDX, RAX);
                a.jcc(CC_NE, later([this] { dispatch_dynamic(); }).from);
                return dispatch(caller);
            }
            if (expected) {
                a.mov_imm(RAX, t.return_to), a.alu(CMP, true, RDX, RAX);
                a.jcc(CC_NE, later([this] { dispatch_dynamic(); }).from);
                return dispatch(t.return_to);
            }
            dispatch_dynamic(returns);
        };
        if (region) {
            const block_flow &f = t.flow[seg];
            if (!use_ctr && !conditional) {
                if (kind == BC || back_to >= 0) go_on(f.taken, target);
                else falls = false, go(constant_target, target);
                return result::end_after;
            }
            // The side that is not laid out next by a jump, the other by going on.
            const i32 taken = kind == BC ? there(f.taken) : back_to, on = there(f.next);
            const bool turned = taken >= 0 && static_cast<u32>(taken) == seg + 1;
            const bool side = !turned;
            if (const i32 to = turned ? on : taken; to < 0) {
                cold &c = turned ? later([this, next] { exit_to(next); }) : later([go, constant_target, target] { go(constant_target, target); });
                jump_if(side, c.from);
                learn(c.st, side);
            } else {
                const u32 block = static_cast<u32>(to);
                join &j = joins[block];
                const bool behind = block <= seg;
                state &was = kept.add();
                was = s;
                learn(s, side);
                if (!met(block)) hand_on(block, s);
                else if (!j.made && !behind) make_place(block);
                const bool straight = !met(block) || (!behind && stands(j));
                s = was;
                if (straight) jump_if(side, j.at);
                else {
                    cold &c = later([this, block, behind, units = units_on()] {
                        set_units(units);
                        arrive(block, behind);
                        a.jmp(joins[block].at);
                    });
                    jump_if(side, c.from);
                    learn(c.st, side);
                }
            }
            learn(s, !side);
            go_on(turned ? taken : on, turned ? target : next);
            return result::end_after;
        }
        if (back && kind == BCLR) {
            if (!(constant_target && target == trace_start)) {
                if (constant_target) a.mov_imm(RDX, target);
                a.mov_imm(RAX, trace_start), a.alu(CMP, true, RDX, RAX);
                a.jcc(CC_NE, later([go] { go(false, 0); }).from);
            }
            return result::back;
        }
        if (has_follow && kind == BCLR) {
            // A return the trace expects: on where LR is that address.
            came_back(follow_ea);
            if (!(constant_target && target == follow_ea)) {
                if (constant_target) a.mov_imm(RDX, target);
                a.mov_imm(RAX, follow_ea), a.alu(CMP, true, RDX, RAX);
                a.jcc(CC_NE, later([go] { go(false, 0); }).from);
            }
            return result::follow;
        }
        if (has_follow || back) {
            const bool stays = back || follow_ea == target; // on where it is taken
            const u64 off = stays ? next : target;
            cold &c = later([go, off] { go(true, off); });
            jump_if(!stays, c.from);
            learn(c.st, !stays);
            learn(s, stays);
            return back ? result::back : result::follow;
        }
        if (!use_ctr && !conditional) {
            go(constant_target, target);
            return result::end_after;
        }
        cold &c = later([go, constant_target, target] { go(constant_target, target); });
        jump_if(true, c.from);
        learn(c.st, true);
        learn(s, false);
        exit_to(next);
        return result::end_after;
    }

    // ---- Every instruction but FP's and VMX's ----
    result emit(u32 op, u32 index) {
        const op_entry *e = PPC::decode(op);
        if (!e || !e->name || skipped(e->name, cia)) return result::end_before;
        const op_id id = e->id;
        const u32 rd = f_rd(op), ra = f_ra(op), rb = f_rb(op);
        const bool rc = op & 1, oe = (op >> 10) & 1;
        if (op == 0x7ffffb78u) { // or r31,r31,r31: the lowest thread priority, at the top of the kernel's spin loops
            // The console's thread gives its core up for 16 cycles here, and the spin counts around it were chosen with that
            // in every round. So many PAUSEs as the machine asks for (layout::spin_pause), then the hand-over as it was.
            for (u32 k = 0; k < L.spin_pause; ++k) a.put8(0xF3), a.put8(0x90);
            if (free) hand_over(next_address());
            return result::done;
        }
        if (access_desc k; describe_access(op, k)) return access(op, k, index);
        switch (id) {
            case op_id::b: case op_id::bc: case op_id::bclr: case op_id::bcctr: return branch(op, id);

            case op_id::addi:
            case op_id::addis: {
                const i64 imm = id == op_id::addi ? f_simm(op) : static_cast<i64>(static_cast<u64>(f_simm(op)) << 16);
                if (!ra) return set_known(rd, static_cast<u64>(imm)), result::done;
                if (is_known(ra)) return touch(ra), set_known(rd, s.value[ra] + static_cast<u64>(imm)), result::done;
                if (!imm) return copy(rd, ra), result::done;
                const u8 x = use(ra), d = def(rd);
                if (d == x) a.alui(ADD, true, d, static_cast<i32>(imm));
                else a.lea(true, d, at(x, static_cast<u32>(imm)));
                return result::done;
            }
            case op_id::addic:
            case op_id::addic_rc: return add_carry(rd, ra, false, -1, f_simm(op), 0, id == op_id::addic_rc), result::done;
            case op_id::subfic: return add_carry(rd, ra, true, -1, f_simm(op), 1, false), result::done;
            case op_id::mulli: {
                const u8 x = use(ra);
                a.imuli(true, def(rd), x, static_cast<i32>(f_simm(op)));
                return result::done;
            }
            case op_id::add: {
                if (oe) return result::end_before;
                if (is_known(ra) && is_known(rb)) touch(ra), touch(rb), set_known(rd, s.value[ra] + s.value[rb]);
                else {
                    const u8 x = use(ra), y = use(rb), d = def(rd);
                    if (d == x) a.alu(ADD, true, d, y);
                    else if (d == y) a.alu(ADD, true, d, x);
                    else a.lea(true, d, at(x, y, 0, 0));
                }
                if (rc) record(rd);
                return result::done;
            }
            case op_id::subf: {
                if (oe) return result::end_before;
                const u8 x = use(ra), y = use(rb), d = def(rd);
                if (d == y) a.alu(SUB, true, d, x);
                else if (d == x) a.neg(true, d), a.alu(ADD, true, d, y);
                else a.mov(true, d, y), a.alu(SUB, true, d, x);
                if (rc) record(rd);
                return result::done;
            }
            case op_id::neg: {
                if (oe) return result::end_before;
                const u8 x = use(ra), d = def(rd);
                if (d != x) a.mov(true, d, x);
                a.neg(true, d);
                if (rc) record(rd);
                return result::done;
            }
            case op_id::addc: if (oe) return result::end_before; return add_carry(rd, ra, false, static_cast<int>(rb), 0, 0, rc), result::done;
            case op_id::adde: if (oe) return result::end_before; return add_carry(rd, ra, false, static_cast<int>(rb), 0, 2, rc), result::done;
            case op_id::addze: if (oe) return result::end_before; return add_carry(rd, ra, false, -1, 0, 2, rc), result::done;
            case op_id::addme: if (oe) return result::end_before; return add_carry(rd, ra, false, -1, -1, 2, rc), result::done;
            case op_id::subfc: if (oe) return result::end_before; return add_carry(rd, ra, true, static_cast<int>(rb), 0, 1, rc), result::done;
            case op_id::subfe: if (oe) return result::end_before; return add_carry(rd, ra, true, static_cast<int>(rb), 0, 2, rc), result::done;
            case op_id::subfze: if (oe) return result::end_before; return add_carry(rd, ra, true, -1, 0, 2, rc), result::done;
            case op_id::subfme: if (oe) return result::end_before; return add_carry(rd, ra, true, -1, -1, 2, rc), result::done;
            case op_id::mullw:
            case op_id::mulld: {
                if (oe) return result::end_before;
                const u8 x = use(ra), y = use(rb);
                if (id == op_id::mullw) {
                    a.movsxd(RAX, x), a.movsxd(RCX, y), a.imul(true, RAX, RCX);
                    a.mov(true, def(rd), RAX);
                } else {
                    a.mov(true, RAX, x), a.imul(true, RAX, y);
                    a.mov(true, def(rd), RAX);
                }
                if (rc) record(rd);
                return result::done;
            }
            case op_id::mulhw:
            case op_id::mulhwu: {
                const u8 x = use(ra), y = use(rb);
                const bool sign = id == op_id::mulhw;
                if (sign) a.movsxd(RAX, x), a.movsxd(RCX, y);
                else a.mov(false, RAX, x), a.mov(false, RCX, y);
                a.imul(true, RAX, RCX);
                a.shi(sign ? SAR : SHR, true, RAX, 32);
                a.mov(true, def(rd, !sign), RAX);
                if (rc) record(rd);
                return result::done;
            }
            case op_id::mulhd:
            case op_id::mulhdu: {
                const u8 x = use(ra), y = use(rb);
                a.mov(true, RAX, x), a.muldiv(id == op_id::mulhd ? 5 : 4, true, y);
                a.mov(true, def(rd), RDX);
                if (rc) record(rd);
                return result::done;
            }
            case op_id::divw: case op_id::divwu: case op_id::divd: case op_id::divdu:
                return oe ? result::end_before : divide(op, id, rc);
            case op_id::cntlzw:
            case op_id::cntlzd: {
                const u8 x = use(rd);
                a.lzcnt(id == op_id::cntlzd, def(ra, true), x);
                if (rc) record(ra);
                return result::done;
            }
            case op_id::andi_rc: case op_id::andis_rc: case op_id::ori: case op_id::oris: case op_id::xori: case op_id::xoris:
                return logical_immediate(op, id);
            case op_id::and_: case op_id::andc: case op_id::or_: case op_id::orc: case op_id::xor_: case op_id::nand: case op_id::nor:
            case op_id::eqv: return logical(op, id, rc);
            case op_id::extsb:
            case op_id::extsh:
            case op_id::extsw: {
                const u8 x = use(rd), d = def(ra);
                if (id == op_id::extsb) a.movsx8(d, x);
                else if (id == op_id::extsh) a.movsx16(d, x);
                else a.movsxd(d, x);
                if (rc) record(ra);
                return result::done;
            }
            case op_id::cmpi: case op_id::cmpli: case op_id::cmp: case op_id::cmpl: {
                const bool wide = (op >> 21) & 1, sign = id == op_id::cmpi || id == op_id::cmp;
                touch(ra);
                ref y;
                if (id == op_id::cmpi) y = constant(static_cast<u64>(f_simm(op)));
                else if (id == op_id::cmpli) y = constant(op & 0xffff);
                else touch(rb), y = key(rb);
                set_compare((op >> 23) & 7, key(ra), y, sign, !wide);
                return result::done;
            }
            case op_id::rlwinm: case op_id::rlwnm: case op_id::rlwimi: case op_id::rldicl: case op_id::rldicr: case op_id::rldic:
            case op_id::rldimi: case op_id::rldcl: case op_id::rldcr: return rotate(op, id, rc);
            case op_id::slw: case op_id::srw: case op_id::sld: case op_id::srd: case op_id::sraw: case op_id::srawi: case op_id::srad:
            case op_id::sradi:
                return shift(op, id, rc);

            case op_id::crand: case op_id::crandc: case op_id::cror: case op_id::crorc: case op_id::crxor: case op_id::crnand:
            case op_id::crnor: case op_id::creqv: return cr_logical(op, id);
            case op_id::mcrf: {
                const u32 to = (op >> 23) & 7, from = (op >> 18) & 7;
                if (to == from) return result::done;
                if (s.cr[from].kind == field::MEM) a.movzx8(RAX, crf_at(from)), a.store8(crf_at(to), RAX);
                s.cr[to] = s.cr[from];
                return result::done;
            }
            case op_id::mfcr: {
                settle(0xff);
                a.movbe_load(8, RAX, crf_at(0)); // field 0's byte the highest
                a.alu(AND, true, RAX, a.k64(0x0f0f0f0f0f0f0f0full));
                const auto gather = [&](u32 k, u64 m) {
                    a.mov(true, RCX, RAX), a.shi(SHR, true, RCX, k), a.alu(OR, true, RAX, RCX);
                    if (m) a.alu(AND, true, RAX, a.k64(m));
                };
                gather(4, 0x00ff00ff00ff00ffull), gather(8, 0x0000ffff0000ffffull), gather(16, 0);
                a.mov(false, def(rd, true), RAX);
                return result::done;
            }
            case op_id::mtcrf: {
                const u32 fxm = (op >> 12) & 0xff;
                const u8 x = use(rd);
                for (u32 f = 0; f < 8; ++f) {
                    if (!(fxm & (0x80u >> f))) continue;
                    a.mov(false, RAX, x);
                    if (f != 7) a.shi(SHR, false, RAX, 28 - 4 * f);
                    a.alui(AND, false, RAX, 0xf);
                    a.store8(crf_at(f), RAX);
                    s.cr[f] = {};
                }
                return result::done;
            }

            case op_id::lwarx: case op_id::ldarx: case op_id::stwcx_rc: case op_id::stdcx_rc:
                if (t.keyed) return result::end_before;
                return reservation(op, id, index);
            case op_id::hostcall: {
                if (has_follow) return result::end_before;
                write_back();
                forget(false);
                a.lea(true, RCX, at(CPU)), a.mov_imm(RDX, op), full_pc(R8, cia), a.lea(true, R9, at(RS, L.rs_budget));
                call(c_entry<HOST_CALL>(&native_run_host_call));
                a.test(true, RAX, RAX);
                a.jcc(CC_E, later([this, index] { out(L.exit_interp, cia, index); }).from);
                a.mov(true, RDX, at(CPU, L.pc));
                dispatch_dynamic();
                return result::end_after;
            }
            case op_id::mftb: {
                const u32 spr = ra | rb << 5;
                if ((spr != 268 && spr != 269) || (live_time_base && (!free || !L.read_tb))) return result::end_before;
                if (live_time_base) a.lea(true, RCX, at(CPU)), call_keeping(read_tb_entry(L));
                else a.mov(true, RAX, at(CPU, L.shared)), a.mov(true, RAX, at(RAX, L.tb));
                if (spr == 269) a.shi(SHR, true, RAX, 32);
                a.mov(true, def(rd, spr == 269), RAX);
                return result::done;
            }
            case op_id::mfspr: return special_register(op, false);
            case op_id::mtspr: return special_register(op, true);

            // A trap: where its condition holds, out before it for the interpreter to take the interrupt.
            case op_id::tw: case op_id::twi: case op_id::td: case op_id::tdi: {
                if (!rd) return result::done;
                const bool imm = id == op_id::twi || id == op_id::tdi, w = id == op_id::td || id == op_id::tdi;
                const u8 x = use(ra), y = imm ? NOREG : use(rb);
                cold &c = later([this, index] { out(L.exit_interp, cia, index); });
                if (imm) a.alui(CMP, w, x, static_cast<i32>(f_simm(op)));
                else a.alu(CMP, w, x, y);
                static constexpr u8 conditions[5] = {CC_L, CC_G, CC_E, CC_B, CC_A};
                for (u32 i = 0; i < 5; ++i)
                    if (rd & (0x10u >> i)) a.jcc(conditions[i], c.from);
                return result::done;
            }
            case op_id::mfmsr: return a.mov(true, def(rd), at(CPU, L.msr)), result::done;
            // mtmsrd L=1: EE and RI from rS; out after it where EE is set and an interrupt may be pending.
            case op_id::mtmsrd: {
                if (!((op >> 16) & 1)) return write_msr(rd, true, index);
                constexpr u32 EE_RI = static_cast<u32>(MSR_EE | MSR_RI);
                const u8 x = use(rd);
                a.mov(true, RAX, at(CPU, L.msr));
                a.alui(AND, true, RAX, static_cast<i32>(~EE_RI));
                a.mov(false, RCX, x), a.alui(AND, false, RCX, static_cast<i32>(EE_RI));
                a.alu(OR, true, RAX, RCX);
                a.store(true, at(CPU, L.msr), RAX);
                cold &c = later([this, index] { refund(index + 1), write_back(), leave_ee(next_address()); });
                a.testi(false, RCX, static_cast<u32>(MSR_EE));
                if (!L.irq_hint) return a.jcc(CC_NE, c.from), result::done;
                const u32 closed = a.jcc8(CC_E);
                a.op(0, 0, 0x80, false, CMP, at(CPU, L.irq_hint), 1), a.put8(0);
                a.jcc(CC_NE, c.from);
                a.bind8(closed);
                return result::done;
            }
            // The rest of what changes the MSR: on in the new mode through mode_stub, all of it native.
            case op_id::mtmsr: return write_msr(rd, false, index);
            case op_id::rfid: case op_id::hrfid: {
                if (!native_modes()) return result::end_before;
                a.mov(true, RAX, at(CPU, L.shared)); // as isync
                a.op(0, 0, 0x80, false, CMP, at(RAX, L.hrmor_staged), 1), a.put8(0);
                a.jcc(CC_NE, later([this, index] { out(L.exit_interp, cia, index); }).from);
                write_back();
                a.mov(true, RCX, at(CPU, id == op_id::rfid ? L.srr1 : L.hsrr1));
                a.mov(true, RDX, at(CPU, id == op_id::rfid ? L.srr0 : L.hsrr0));
                a.alui(AND, true, RDX, -4);
                a.test(true, RCX, RCX); // SF
                const u32 wide = a.jcc8(CC_S);
                a.mov(false, RDX, RDX);
                a.bind8(wide);
                enter_mode();
                return result::end_after;
            }
            // The System Call interrupt (core::deliver).
            case op_id::sc: {
                const u32 lev = (op >> 5) & 0x7f;
                if (!native_modes() || lev > 1 || (t.keyed && next_address() >> 31)) return result::end_before;
                write_back();
                full_pc(RDX, next_address());
                a.store(true, at(CPU, L.srr0), RDX);
                a.mov(true, RAX, at(CPU, L.msr));
                a.mov_imm(RCX, SRR1_FROM_MSR);
                a.alu(AND, true, RCX, RAX);
                a.store(true, at(CPU, L.srr1), RCX);
                interrupt_msr(a, L, lev ? 0 : LPCR_LPES1);
                a.alui(ADD, true, at(CPU, L.interrupts_taken), 1);
                a.mov_imm(RDX, 0xc00);
                enter_mode();
                return result::end_after;
            }
            case op_id::isync: {
                if (L.hrmor_staged == ~0u) return result::end_before;
                a.mov(true, RAX, at(CPU, L.shared));
                a.op(0, 0, 0x80, false, CMP, at(RAX, L.hrmor_staged), 1), a.put8(0);
                a.jcc(CC_NE, later([this, index] { out(L.exit_interp, cia, index); }).from);
                return result::done;
            }
            // x86-64 keeps every order but a store's with a later load: the heavyweight sync's alone needs an instruction.
            case op_id::sync:
                if (((op >> 21) & 3) != 1) a.full_barrier();
                return result::done;
            case op_id::eieio: return result::done;
            case op_id::tlbsync: return a.full_barrier(), result::done;
            case op_id::dcbt: case op_id::dcbtst: case op_id::dcbf: case op_id::dcbst:
                report_unmodelled("ppc instruction run as a no-op (no caches are modelled)", e->name);
                return result::done;
            case op_id::dcbz: {
                const u32 size = (op & (1u << 21)) ? 128 : 32;
                mem m = window(ra ? static_cast<int>(ra) : -1, static_cast<int>(rb), 0, size);
                a.v3(0, 0x57, 0, 0, 0);
                for (u32 d = 0; d < size; d += 16, m.disp += 16) note_site(index), a.vstore(m, 0);
                return result::done;
            }
            default: break;
        }
        if (!L.guards) return result::end_before;
        const result r = floating(op, id, index);
        return r == result::end_before ? vector(op, e, index) : r;
    }
