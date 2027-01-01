    // A CR field from the flags of the last compare: LT GT EQ from (lt, gt), EQ, then SO from XER.
    void cr_from_flags(u32 field, cond lt, cond gt) {
        if (cr_pending == static_cast<i32>(field)) cr_pending = -1; // this byte supersedes it
        use(USE_CR + field, true);
        use(USE_XER, false);
        a.cset(T0, lt);
        a.cset(T1, gt);
        a.cset(T2, EQ);
        a.lsl_imm(T0, T0, 3, false);
        a.orr(T0, T0, T1, false, 0, 2);
        a.orr(T0, T0, T2, false, 0, 1);
        a.ldr_off(T1, CPU, L.xer, 4);
        a.orr(T0, T0, T1, false, 1, 31); // | xer >> 31
        a.str_off(T0, CPU, L.crf + field, 1);
        // Native flags (rule 1): none of the above sets NZCV, so it still holds the compare. Where
        // this is the last thing an instruction emits, a bc right after it on this field's LT, GT
        // or EQ takes its condition from the flags instead of the CR byte.
        flags_field = static_cast<i32>(field), flags_lt = lt, flags_gt = gt, flags_pos = a.pos();
    }
    // The instruction being emitted's address.
    u64 cia_now{};
    // XER[CA] in the host's C flag (rule 1): where a carrying instruction's code ends with C equal
    // to the CA it stored, the next instruction, if it reads CA, takes it from C.
    u32 carry_pos{~0u};
    bool pending_carry{};
    // The compare's field the flags still hold at an instruction's start (-1: none).
    i32 flags_field{-1}, pending_flags{-1};
    cond flags_lt{LT}, flags_gt{GT};
    u32 flags_pos{};
    // Lazy CR (2026-12-12): the field a compare set, held as its NZCV in CRSNAP rather than as the
    // CR byte (ten instructions a compare, most never read: the next compare writes the field
    // first), signed or not; -1 none. Its byte is built where something needs it: on every way out
    // (write_back, back_edge: there only, the state left as it is), before any instruction keeps_cr
    // does not list, before a bc reads its byte (cr_ready), and at a fault from the site's map.
    i32 cr_pending{-1};
    // The trace's side tails (jit::side_tail) a branch's static exit may go on into, and the exits
    // that do: (the b's position, the tail). Off (nullptr) while the tails themselves are compiled.
    const std::vector<side_tail> *tails{};
    std::vector<std::pair<u32, u32>> tail_jumps;
    bool cr_pending_signed{};
    // The pending field's byte to the register file (x16, x17 scratch: the dispatch's; no flags,
    // CRSNAP kept). The state as it was: for code on one way out, or before cr_sync drops it.
    void cr_store() {
        if (cr_pending < 0) return;
        a.lsr_imm(D0, CRSNAP, 26, false); // the NZCV nibble times 4
        a.mov_imm(D1, cr_nibbles(cr_pending_signed));
        a.lsrv(D1, D1, D0);
        a.and_imm(D1, D1, 0xe, false);
        a.ldr_off(D0, CPU, L.xer, 4);
        a.orr(D1, D1, D0, false, 1, 31); // | XER[SO]
        a.str_off(D1, CPU, L.crf + static_cast<u32>(cr_pending), 1);
        d1_vbase = false;
    }
    // ... and no longer pending (on the one way on).
    void cr_sync() {
        cr_store();
        cr_pending = -1;
    }
    // Before code reads field f's byte.
    void cr_ready(u32 f) {
        if (cr_pending == static_cast<i32>(f)) cr_sync();
    }
    // The field from here on the flags just set: kept in CRSNAP (an earlier pending value of it is dead: this one overwrites
    // it), and in NZCV for a bc right after (as cr_from_flags leaves them).
    void cr_lazy(u32 field, bool is_signed) {
        a.mrs_nzcv(CRSNAP);
        cr_pending = static_cast<i32>(field);
        cr_pending_signed = is_signed;
        flags_field = static_cast<i32>(field), flags_lt = is_signed ? LT : LO, flags_gt = is_signed ? GT : HI, flags_pos = a.pos();
    }
    // Rc=1: CR0 from the result, in the mode's width.
    void record(u32 v) {
        if (lazy_cr() && !cr_as_was()) { // pending, as a compare's (most are read by the next branch alone, or not at all)
            if (cr_pending > 0) cr_sync();
            use(USE_CR, true);
            a.cmp_imm(v, 0, sf);
            cr_lazy(0, true);
            return;
        }
        a.cmp_imm(v, 0, sf);
        cr_from_flags(0, LT, GT);
    }
