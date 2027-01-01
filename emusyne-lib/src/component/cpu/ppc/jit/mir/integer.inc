front::result front::emit(u32 op, u32 index) {
    const op_entry *e = PPC::decode(op);
    if (!e || !e->name) return result::end_before;
    const std::string_view name = e->name;
    if (refused_by_name(name)) return result::end_before;
    const u32 rd = f_rd(op), ra = f_ra(op), rb = f_rb(op);
    const bool rc = op & 1, oe = (op >> 10) & 1;

    // or r31,r31,r31, the very-low-priority hint at the top of the kernel's spin loops (the direct tier's): the same, its
    // pauses by a call (MIR has no such instruction; the kernel's loops are the direct tier's, so this is seldom met).
    if (op == 0x7ffffb78u) {
        if (L.spin_pause) (void)call(reinterpret_cast<const void *>(&spin_pauses), {KU(L.spin_pause)});
        if (free) hand_over(sf ? cia + 4 : ((cia + 4) & 0xffffffffull));
        return result::done;
    }

    if (name == "b" || name == "bc" || name == "bclr" || name == "bcctr") return emit_branch(op, name);
    if (access_desc k; describe_access(op, k)) return emit_access(op, k, index);

    // ---- Immediate arithmetic ----
    if (name == "addi" || name == "addis") {
        const i64 imm = name == "addi" ? f_simm(op) : static_cast<i64>(static_cast<u64>(f_simm(op)) << 16);
        wr(rd, ra ? R(op3(MIR_ADD, R(g[ra]), K(imm))) : K(imm));
        return result::done;
    }
    if (name == "addic" || name == "addic." || name == "subfic") {
        MIR_reg_t ca;
        const MIR_reg_t v = name == "subfic" ? add3(R(notv(R(g[ra]))), K(f_simm(op)), K(1), &ca)
                                             : add3(R(g[ra]), K(f_simm(op)), K(0), &ca);
        wr(rd, R(v));
        set_ca(ca);
        if (name == "addic.") record(v);
        return result::done;
    }
    if (name == "mulli") {
        wr(rd, R(op3(MIR_MUL, R(g[ra]), K(f_simm(op)))));
        return result::done;
    }

    // ---- XO-form adds and subtracts (OE, which sets OV and SO, stays the direct tier's) ----
    struct xo { const char *name; int a, b, cin; bool carry; }; // a: 0 rA, 1 ~rA; b: 0 rB, 1 zero, 2 ~0; cin: 0, 1, 2 CA
    static constexpr xo xos[] = {
        {"add", 0, 0, 0, false},   {"addc", 0, 0, 0, true},    {"adde", 0, 0, 2, true},
        {"addze", 0, 1, 2, true},  {"addme", 0, 2, 2, true},   {"subf", 1, 0, 1, false},
        {"subfc", 1, 0, 1, true},  {"subfe", 1, 0, 2, true},   {"subfze", 1, 1, 2, true},
        {"subfme", 1, 2, 2, true}, {"neg", 1, 1, 1, false},
    };
    for (const xo &x : xos) {
        if (name != x.name) continue;
        if (oe) return result::end_before;
        // subf and neg with no carry: rB - rA and -rA (~rA + rB + 1 is three of MIR's).
        if (x.a == 1 && x.cin == 1 && !x.carry) {
            const MIR_reg_t v = x.b == 0 ? op3(MIR_SUB, R(g[rb]), R(g[ra])) : op2(MIR_NEG, R(g[ra]));
            wr(rd, R(v));
            if (rc) record(v);
            return result::done;
        }
        const MIR_op_t a = x.a ? R(notv(R(g[ra]))) : R(g[ra]);
        const MIR_op_t b = x.b == 0 ? R(g[rb]) : x.b == 1 ? K(0) : K(-1);
        const MIR_op_t cin = x.cin == 2 ? R(get_ca()) : K(x.cin);
        MIR_reg_t ca{};
        const MIR_reg_t v = add3(a, b, cin, x.carry ? &ca : nullptr);
        wr(rd, R(v));
        if (x.carry) set_ca(ca);
        if (rc) record(v);
        return result::done;
    }
    if (name == "mullw") {
        if (oe) return result::end_before;
        const MIR_reg_t v = op3(MIR_MUL, R(sext32(R(g[ra]))), R(sext32(R(g[rb]))));
        wr(rd, R(v));
        if (rc) record(v);
        return result::done;
    }
    if (name == "mulhw" || name == "mulhwu") {
        const bool s = name == "mulhw";
        const MIR_reg_t p = op3(MIR_MUL, R(s ? sext32(R(g[ra])) : zext32(R(g[ra]))), R(s ? sext32(R(g[rb])) : zext32(R(g[rb]))));
        const MIR_reg_t v = s ? sext32(R(op3(MIR_URSH, R(p), K(32)))) : op3(MIR_URSH, R(p), K(32));
        wr(rd, R(v));
        if (rc) record(v);
        return result::done;
    }
    if (name == "mulld") {
        if (oe) return result::end_before;
        const MIR_reg_t v = op3(MIR_MUL, R(g[ra]), R(g[rb]));
        wr(rd, R(v));
        if (rc) record(v);
        return result::done;
    }
    // The 128-bit product's high doubleword (the fork's UMULH/SMULH: umulh, smulh).
    if (name == "mulhd" || name == "mulhdu") {
        const MIR_reg_t v = op3(name == "mulhd" ? MIR_SMULH : MIR_UMULH, R(g[ra]), R(g[rb]));
        wr(rd, R(v));
        if (rc) record(v);
        return result::done;
    }
    // Leading zeros of rS's low word or doubleword into rA (the fork's CLZS/CLZ: clz).
    if (name == "cntlzw" || name == "cntlzd") {
        const MIR_reg_t v = op2(name == "cntlzw" ? MIR_CLZS : MIR_CLZ, R(g[rd]));
        wr(ra, R(v));
        if (rc) record(v);
        return result::done;
    }
    if (name == "divw" || name == "divwu" || name == "divd" || name == "divdu") {
        if (oe) return result::end_before;
        const bool word = name == "divw" || name == "divwu", sign = name == "divw" || name == "divd";
        const MIR_reg_t a = word ? (sign ? sext32(R(g[ra])) : zext32(R(g[ra]))) : op2(MIR_MOV, R(g[ra]));
        const MIR_reg_t b = word ? (sign ? sext32(R(g[rb])) : zext32(R(g[rb]))) : op2(MIR_MOV, R(g[rb]));
        // Book I's undefined cases (by zero, the most negative by -1) give 0: the divisor made 1
        // there, the quotient masked.
        MIR_reg_t bad = op3(MIR_EQ, R(b), K(0));
        if (sign) {
            const i64 most_negative = word ? INT32_MIN : INT64_MIN;
            const MIR_reg_t over = op3(MIR_AND, R(op3(MIR_EQ, R(a), K(most_negative))), R(op3(MIR_EQ, R(b), K(-1))));
            bad = op3(MIR_OR, R(bad), R(over));
        }
        const MIR_reg_t safe = op3(MIR_OR, R(b), R(bad)); // 0 -> 1; -1 stays -1 but then a is not divided
        const MIR_reg_t a_safe = op3(MIR_AND, R(a), R(op3(MIR_SUB, R(bad), K(1))));
        MIR_reg_t q = op3(sign ? MIR_DIV : MIR_UDIV, R(a_safe), R(safe));
        q = op3(MIR_AND, R(q), R(op3(MIR_SUB, R(bad), K(1))));
        if (word) q = zext32(R(q));
        wr(rd, R(q));
        if (rc) record(q);
        return result::done;
    }

    // ---- Logical (results in rA, the source in rS's place) ----
    if (name == "andi." || name == "andis." || name == "ori" || name == "oris" || name == "xori" || name == "xoris") {
        const u64 imm = (name.back() == 's' || name == "andis.") ? f_uimm(op) << 16 : f_uimm(op);
        const MIR_insn_code_t c = name[0] == 'a' ? MIR_AND : name[0] == 'o' ? MIR_OR : MIR_XOR;
        const MIR_reg_t v = op3(c, R(g[rd]), KU(imm));
        wr(ra, R(v));
        if (name[0] == 'a') record(v);
        return result::done;
    }
    struct lg { const char *name; MIR_insn_code_t c; bool invert_b, invert_result; };
    static constexpr lg lgs[] = {
        {"and", MIR_AND, false, false}, {"andc", MIR_AND, true, false}, {"or", MIR_OR, false, false},
        {"orc", MIR_OR, true, false},   {"xor", MIR_XOR, false, false}, {"nand", MIR_AND, false, true},
        {"nor", MIR_OR, false, true},   {"eqv", MIR_XOR, false, true},
    };
    for (const lg &x : lgs) {
        if (name != x.name) continue;
        const MIR_op_t b = x.invert_b ? R(op3(MIR_XOR, R(g[rb]), K(-1))) : R(g[rb]);
        MIR_reg_t v = op3(x.c, R(g[rd]), b);
        if (x.invert_result) v = op3(MIR_XOR, R(v), K(-1));
        wr(ra, R(v));
        if (rc) record(v);
        return result::done;
    }
    if (name == "extsb" || name == "extsh" || name == "extsw") {
        const MIR_reg_t v = op2(name == "extsb" ? MIR_EXT8 : name == "extsh" ? MIR_EXT16 : MIR_EXT32, R(g[rd]));
        wr(ra, R(v));
        if (rc) record(v);
        return result::done;
    }

    // ---- Compares ----
    if (name == "cmpi" || name == "cmpli" || name == "cmp" || name == "cmpl") {
        const u32 field = (op >> 23) & 7;
        const bool wide = (op >> 21) & 1, sign = name == "cmpi" || name == "cmp";
        const auto narrow = [&](MIR_reg_t v) -> MIR_op_t { return wide ? R(v) : R(sign ? sext32(R(v)) : zext32(R(v))); };
        const MIR_op_t x = narrow(g[ra]);
        const MIR_op_t y = name == "cmpi" ? K(f_simm(op)) : name == "cmpli" ? KU(f_uimm(op)) : narrow(g[rb]);
        set_field(field, x, y, sign);
        return result::done;
    }

    // ---- Rotates and shifts ----
    if (name == "rlwinm" || name == "rlwnm" || name == "rlwimi") {
        const u32 mb = (op >> 6) & 31, me = (op >> 1) & 31;
        const u64 m = mask64(mb + 32, me + 32);
        const MIR_op_t n = name == "rlwnm" ? R(g[rb]) : K((op >> 11) & 31);
        // A constant rotate under a mask within the low word (mb <= me): its shifts (rot_masked). A
        // mask that wraps takes the high word's bits too: the doubled word's rotate.
        MIR_reg_t v = name != "rlwnm" && mb <= me ? rot_masked(g[rd], (op >> 11) & 31, 32, m)
                                                  : op3(MIR_AND, R(rotl32(g[rd], n)), KU(m));
        if (name == "rlwimi") v = op3(MIR_OR, R(v), R(op3(MIR_AND, R(g[ra]), KU(~m))));
        wr(ra, R(v));
        if (rc) record(v);
        return result::done;
    }
    if (name == "rldicl" || name == "rldicr" || name == "rldic" || name == "rldimi" || name == "rldcl" || name == "rldcr") {
        const u32 sh = ((op >> 11) & 31) | ((op & 2) << 4), mb = ((op >> 6) & 31) | (op & 0x20);
        const bool by_reg = name == "rldcl" || name == "rldcr";
        const u64 m = name == "rldicl" || name == "rldcl" ? mask64(mb, 63)
                      : name == "rldicr" || name == "rldcr" ? mask64(0, mb)
                                                            : mask64(mb, 63 - sh);
        MIR_reg_t v = by_reg ? op3(MIR_AND, R(rotl64(g[rd], R(g[rb]))), KU(m)) : rot_masked(g[rd], sh, 64, m);
        if (name == "rldimi") v = op3(MIR_OR, R(v), R(op3(MIR_AND, R(g[ra]), KU(~m))));
        wr(ra, R(v));
        if (rc) record(v);
        return result::done;
    }
    if (name == "slw" || name == "srw" || name == "sld" || name == "srd") {
        const bool word = name[2] == 'w', left = name[1] == 'l';
        const MIR_reg_t n = op3(MIR_AND, R(g[rb]), K(word ? 63 : 127));
        const MIR_reg_t big = op3(MIR_UGT, R(n), K(word ? 31 : 63));
        const MIR_reg_t x = word ? zext32(R(g[rd])) : op2(MIR_MOV, R(g[rd]));
        const MIR_reg_t s = op3(MIR_AND, R(n), K(63));
        MIR_reg_t v = op3(left ? MIR_LSH : MIR_URSH, R(x), R(s));
        if (word) v = zext32(R(v));
        v = op3(MIR_AND, R(v), R(op3(MIR_SUB, R(big), K(1)))); // 0 past the width
        wr(ra, R(v));
        if (rc) record(v);
        return result::done;
    }
    if (name == "sraw" || name == "srawi" || name == "srad" || name == "sradi") {
        const bool word = name[3] == 'w';
        const bool imm = name.back() == 'i';
        const u32 width = word ? 32 : 64;
        // The count: srawi's sh, sradi's 6-bit sh; sraw's rB & 63, srad's rB & 127.
        MIR_op_t n;
        if (imm) n = K(word ? (op >> 11) & 31 : (((op >> 11) & 31) | ((op & 2) << 4)));
        else n = R(op3(MIR_AND, R(g[rb]), K(word ? 63 : 127)));
        const MIR_reg_t s = word ? sext32(R(g[rd])) : op2(MIR_MOV, R(g[rd]));
        // Past the width: all sign; else s >> n. One shift by min(n, width - 1) gives both.
        const MIR_reg_t big = op3(MIR_UGT, n, K(width - 1));
        const MIR_reg_t clamp = n.mode == MIR_OP_INT ? op2(MIR_MOV, K(std::min<i64>(n.u.i, width - 1)))
                                                     : op3(MIR_OR, R(op3(MIR_AND, n, R(op3(MIR_SUB, R(big), K(1))))),
                                                           R(op3(MIR_AND, K(width - 1), R(op2(MIR_NEG, R(big))))));
        const MIR_reg_t shifted = op3(MIR_RSH, R(s), R(clamp));
        const MIR_reg_t v = word ? sext32(R(shifted)) : shifted;
        // CA: negative and a one bit shifted out (all of them past the width).
        const MIR_reg_t neg = op3(MIR_LT, R(s), K(0));
        const MIR_reg_t lost_mask = op3(MIR_SUB, R(op3(MIR_LSH, K(1), R(clamp))), K(1));
        const MIR_reg_t lost = op3(MIR_NE, R(op3(MIR_AND, R(s), R(lost_mask))), K(0));
        const MIR_reg_t ca = op3(MIR_AND, R(neg), R(op3(MIR_OR, R(lost), R(big))));
        set_ca(ca);
        wr(ra, R(v));
        if (rc) record(v);
        return result::done;
    }

    // ---- The condition register ----
    struct crop { const char *name; MIR_insn_code_t c; bool invert_b, invert_result; };
    static constexpr crop crops[] = {
        {"crand", MIR_AND, false, false}, {"crandc", MIR_AND, true, false}, {"cror", MIR_OR, false, false},
        {"crorc", MIR_OR, true, false},   {"crxor", MIR_XOR, false, false}, {"crnand", MIR_AND, false, true},
        {"crnor", MIR_OR, false, true},   {"creqv", MIR_XOR, false, true},
    };
    for (const crop &x : crops) {
        if (name != x.name) continue;
        const MIR_reg_t a = cr_bit(ra);
        MIR_reg_t b = cr_bit(rb);
        if (x.invert_b) b = op3(MIR_XOR, R(b), K(1));
        MIR_reg_t v = op3(x.c, R(a), R(b));
        if (x.invert_result) v = op3(MIR_XOR, R(v), K(1));
        set_cr_bit(rd, v);
        return result::done;
    }
    if (name == "mcrf") {
        const u32 to = (op >> 23) & 7, from = (op >> 18) & 7;
        st(MIR_T_U8, L.crf + to, cpu, R(ld(MIR_T_U8, L.crf + from, cpu)));
        cmp[to] = cmp[from];
        return result::done;
    }
    if (name == "mfcr") {
        MIR_reg_t v = op2(MIR_MOV, K(0));
        for (u32 fld = 0; fld < 8; ++fld) {
            const MIR_reg_t b = op3(MIR_AND, R(ld(MIR_T_U8, L.crf + fld, cpu)), K(0xf));
            v = op3(MIR_OR, R(v), R(op3(MIR_LSH, R(b), K((7 - fld) * 4))));
        }
        wr(rd, R(v));
        return result::done;
    }
    if (name == "mtcrf") {
        const u32 fxm = (op >> 12) & 0xff;
        for (u32 fld = 0; fld < 8; ++fld) {
            if (!(fxm & (0x80u >> fld))) continue;
            st(MIR_T_U8, L.crf + fld, cpu, R(op3(MIR_AND, R(op3(MIR_URSH, R(g[rd]), K((7 - fld) * 4))), K(0xf))));
            cmp[fld].valid = false;
        }
        return result::done;
    }

    if (name == "lwarx" || name == "ldarx" || name == "stwcx." || name == "stdcx.") return emit_reservation(op, name, index);

    // ---- hostcall (HOST_CALL): the machine's call, then on to the pc it set (as bclr to LR) ----
    // Every guest register to memory first (the call reads and may write them) and back from it
    // after; its cycles off the budget in the run state. Where the machine has none, out to the
    // interpreter at it, which stops there. Not where the trace goes on past it (the trace builder
    // ends a segment at it), as the direct tier.
    if (name == "hostcall") {
        if (has_follow) return result::end_before;
        write_back();
        dirty = 0;
        const MIR_reg_t budget_at = op3(MIR_ADD, R(rs), K(L.rs_budget));
        const MIR_reg_t ran = call(reinterpret_cast<const void *>(&host_call_from_mir), {core_itself(), KU(op), KU(cia), R(budget_at)});
        const MIR_label_t went = label();
        br3(MIR_BNE, went, R(ran), K(0));
        refund(index);
        leave_with(L.exit_interp, cia);
        bind(went);
        dispatch_reg(ld(MIR_T_I64, L.pc, cpu), sf);
        return result::end_after;
    }

    // ---- The time base (the direct tier's three ways) ----
    if (name == "mftb") {
        const u32 spr = ((op >> 16) & 31) | (((op >> 11) & 31) << 5);
        if (spr != 268 && spr != 269) return result::end_before;
        MIR_reg_t tb;
        if (live_time_base && free && live_tb.anchor && L.tb_seen && !X86_HOST) {
            // Free running, inline where the machine gave its sources: what bus::live_time_base
            // computes. now = the anchor's machine cycles + (cntvct - its counter) * the rate (0
            // before it); live = the shared TB + (now > the timeline ? now / 64 - timeline / 64 :
            // 0), never below what this thread read last (tb_seen, stored).
            const MIR_reg_t counter = T();
            put(MIR_new_insn(ctx, MIR_READ_COUNTER, R(counter)));
            const MIR_reg_t anchor = op2(MIR_MOV, KU(reinterpret_cast<u64>(live_tb.anchor)));
            const MIR_reg_t a0 = ld(MIR_T_I64, 0, anchor);
            const MIR_reg_t after = op3(MIR_UGT, R(counter), R(a0));
            const MIR_reg_t ticks = op3(MIR_AND, R(op3(MIR_SUB, R(counter), R(a0))), R(op2(MIR_NEG, R(after))));
            const MIR_reg_t rate = op2(MIR_MOV, KU(live_tb.mc_per_tick_q32));
            const MIR_reg_t lo = op3(MIR_MUL, R(ticks), R(rate)), hi = op3(MIR_UMULH, R(ticks), R(rate));
            const MIR_reg_t scaled = op3(MIR_OR, R(op3(MIR_LSH, R(hi), K(32))), R(op3(MIR_URSH, R(lo), K(32))));
            const MIR_reg_t now = op3(MIR_ADD, R(scaled), R(ld(MIR_T_I64, 8, anchor)));
            const MIR_reg_t timeline = ld(MIR_T_I64, 0, op2(MIR_MOV, KU(reinterpret_cast<u64>(live_tb.timeline))));
            const MIR_reg_t shared_tb = ld(MIR_T_I64, L.tb, ld(MIR_T_I64, L.shared, cpu));
            const MIR_reg_t ahead = op3(MIR_UGT, R(now), R(timeline));
            const MIR_reg_t step = op3(MIR_SUB, R(op3(MIR_URSH, R(now), K(6))), R(op3(MIR_URSH, R(timeline), K(6))));
            const MIR_reg_t live = op3(MIR_ADD, R(shared_tb), R(op3(MIR_AND, R(step), R(op2(MIR_NEG, R(ahead))))));
            const MIR_reg_t seen = ld(MIR_T_I64, L.tb_seen, cpu);
            const MIR_reg_t below = op3(MIR_ULT, R(live), R(seen));
            // max(live, seen): live + (seen - live) where below.
            tb = op3(MIR_ADD, R(live), R(op3(MIR_AND, R(op3(MIR_SUB, R(seen), R(live))), R(op2(MIR_NEG, R(below))))));
            st(MIR_T_I64, L.tb_seen, cpu, R(tb));
        } else if (live_time_base) {
            // Free running, no sources: the machine's function called (rule 1: a call, not an exit).
            if (!free || !L.read_tb) return result::end_before;
            tb = call(L.read_tb, {core_itself()});
        } else {
            // The fixed clock: the shared time base, loaded.
            tb = ld(MIR_T_I64, L.tb, ld(MIR_T_I64, L.shared, cpu));
        }
        wr(rd, spr == 269 ? R(op3(MIR_URSH, R(tb), K(32))) : R(tb));
        return result::done;
    }

    // ---- LR, CTR, XER ----
    if (name == "mfspr" || name == "mtspr") {
        const u32 spr = ((op >> 16) & 31) | (((op >> 11) & 31) << 5);
        if (spr != 1 && spr != 8 && spr != 9) return result::end_before;
        const u32 at = spr == 8 ? L.lr : spr == 9 ? L.ctr : L.xer;
        const MIR_type_t t = spr == 1 ? MIR_T_U32 : MIR_T_I64;
        if (name == "mfspr") wr(rd, R(ld(t, at, cpu)));
        else st(t, at, cpu, R(g[rd]));
        return result::done;
    }

    // ---- Traps, the MSR, barriers, caches (the direct tier's, ppc_jit.cpp) ----
    // A trap: where its condition holds, out before it for the interpreter to take the Program
    // interrupt (the trap and everything after it refunded). tw's operands are the low words
    // sign-extended, as the interpreter's (trap_condition).
    if (name == "tw" || name == "twi" || name == "td" || name == "tdi") {
        const u32 to = rd;
        if (!to) return result::done;
        const bool imm = name.back() == 'i', dword = name[1] == 'd';
        const MIR_reg_t x = dword ? op2(MIR_MOV, R(g[ra])) : sext32(R(g[ra]));
        const MIR_op_t y = imm ? K(f_simm(op)) : dword ? R(op2(MIR_MOV, R(g[rb]))) : R(sext32(R(g[rb])));
        static constexpr MIR_insn_code_t conds[5] = {MIR_LT, MIR_GT, MIR_EQ, MIR_ULT, MIR_UGT};
        MIR_reg_t hit = op2(MIR_MOV, K(0));
        for (u32 i = 0; i < 5; ++i)
            if (to & (0x10u >> i)) hit = op3(MIR_OR, R(hit), R(op3(conds[i], R(x), y)));
        const MIR_label_t fine = label();
        br3(MIR_BEQ, fine, R(hit), K(0));
        write_back();
        refund(index);
        leave_with(L.exit_interp, cia);
        bind(fine);
        return result::done;
    }
    if (name == "mfmsr") {
        wr(rd, R(ld(MIR_T_I64, L.msr, cpu)));
        return result::done;
    }
    // mtmsrd L=1: EE and RI from rS. Where EE is then set and the thread's irq_hint says an
    // interrupt may be pending, out at the next instruction for the loop to ask (the direct tier's).
    if (name == "mtmsrd" && ((op >> 16) & 1)) {
        constexpr u64 EE_RI = MSR_EE | MSR_RI;
        const MIR_reg_t kept = op3(MIR_AND, R(ld(MIR_T_I64, L.msr, cpu)), KU(~EE_RI));
        const MIR_reg_t msr = op3(MIR_OR, R(kept), R(op3(MIR_AND, R(g[rd]), KU(EE_RI))));
        st(MIR_T_I64, L.msr, cpu, R(msr));
        const MIR_label_t stay = label();
        br3(MIR_BEQ, stay, R(op3(MIR_AND, R(msr), KU(MSR_EE))), K(0));
        if (L.irq_hint) br3(MIR_BEQ, stay, R(ld(MIR_T_U8, L.irq_hint, cpu)), K(0));
        write_back();
        refund(index + 1);
        leave_with(L.exit_ee, sf ? cia + 4 : ((cia + 4) & 0xffffffffull));
        bind(stay);
        return result::done;
    }
    // isync: a staged HRMOR takes effect there (out before it for the interpreter); else nothing.
    if (name == "isync") {
        if (PPC::strong_order()) put(MIR_new_insn(ctx, MIR_FENCE)); // XBOX360_STRONG_ORDER's test
        if (L.hrmor_staged == ~0u) return result::end_before;
        const MIR_reg_t shared = ld(MIR_T_I64, L.shared, cpu);
        const MIR_label_t none = label();
        br3(MIR_BEQ, none, R(ld(MIR_T_U8, L.hrmor_staged, shared)), K(0));
        write_back();
        refund(index);
        leave_with(L.exit_interp, cia);
        bind(none);
        return result::done;
    }
    if (name == "sync" || name == "eieio" || name == "tlbsync") {
        put(MIR_new_insn(ctx, MIR_FENCE));
        return result::done;
    }
    // The cache hints: the interpreter's no-ops (no caches are modelled), reported as it does.
    if (name == "dcbt" || name == "dcbtst" || name == "dcbf" || name == "dcbst") {
        report_unmodelled("ppc instruction run as a no-op (no caches are modelled)", name.data());
        return result::done;
    }
    // dcbz: the block (32 bytes, or 128 with bit 21, dcbz128) zeroed, a doubleword at a time, each
    // store its own site (a fault re-runs the whole instruction in the interpreter).
    if (name == "dcbz") {
        const u64 size = (op & (1u << 21)) ? 128 : 32;
        const MIR_reg_t ea = ra == 0 ? op2(MIR_MOV, R(g[rb])) : op3(MIR_ADD, R(g[ra]), R(g[rb]));
        MIR_reg_t off;
        if (!sf) off = op3(MIR_AND, R(zext32(R(ea))), KU(~(size - 1)));
        else {
            const MIR_reg_t at = op3(MIR_AND, R(ea), KU(~(size - 1)));
            const MIR_reg_t nz = op3(MIR_NE, R(op3(MIR_URSH, R(at), K(32))), K(0));
            const MIR_reg_t keep = op3(MIR_AND, R(at), R(op3(MIR_SUB, R(nz), K(1))));
            off = op3(MIR_OR, R(keep), R(op3(MIR_LSH, R(nz), K(32))));
        }
        const MIR_reg_t base = op3(MIR_ADD, R(win), R(off));
        const MIR_reg_t zero = op2(MIR_MOV, K(0));
        for (u64 d = 0; d < size; d += 8) {
            const u32 id = site(index);
            I2(MIR_MOV, marked(M(MIR_T_I64, static_cast<i64>(d), base), id), R(zero));
            keep_alive(id);
        }
        return result::done;
    }
    // FP and VMX, under the block's guard (only where the host can arm guard pages, as the direct
    // tier). VMX not yet on x86-64 (its emitter's are NEON words).
    if (L.guards) {
        if (fp_vars) {
            const result r = emit_fp(op, name, index);
            if (r != result::end_before) return r;
        }
        return X86_HOST && !host_vmx_lowering() ? result::end_before : emit_vmx(op, name, index);
    }
    return result::end_before;
}
