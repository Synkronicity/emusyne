    // The hypervisor's real mode (trace::keyed): its addresses without the key, which stays in the PC's upper word. One
    // trace serves every key: a PC written is its low word alone, a link's address takes the PC's key, a data address
    // with a key is folded where the chain folds them (effective), as the cached interpreter's keyed blocks do.
    bool keyed{};
    // The PC as an exit leaves it: `pc`, in keyed code its low word (the key above it stays).
    void store_pc(u32 scratch, u64 pc) {
        a.mov_imm(scratch, keyed ? pc & 0xffffffffull : pc);
        a.str_off(scratch, CPU, L.pc, keyed ? 4 : 8);
    }
    // `pc` as the PC holds it, into `to`: with its key in keyed code (`pc` below 2 GB there).
    void full_pc(u32 to, u64 pc) {
        if (!keyed) return a.mov_imm(to, pc);
        a.ldr_off(to, CPU, L.pc + 4, 4);
        a.lsl_imm(to, to, 32);
        orr_const(to, to, pc & 0xffffffffull);
    }
    // To a record of the CI's by its P (h_go_pc64), everything written back.
    void go_through(void *p) {
        budget_out();
        a.mov_imm(D1, reinterpret_cast<u64>(p));
        a.ldp(WIN, D0, D1, -16);
        a.br(D0);
        d1_vbase = false;
    }
    // Out of native code to the run loop: the budget back to the run state first.
    void leave() {
        budget_out();
        a.ret();
    }
    // ---- Mode changes (a64_mode_stub) ----
    // Whether sc, rfid, hrfid, mtmsr, mtmsrd and an interrupt let through go on in native code (the engine's chains go on
    // in place and the machine gives each mode's facts: layout::modes). XBOX360_JIT_MODES=0: the cached interpreter's.
    bool native_modes() const { return L.modes && a64_mode_stub(L); }
    // On in the mode of the MSR in T0 at the PC in T1, everything written back.
    void enter_mode() {
        budget_out();
        a.mov_imm(D0, reinterpret_cast<u64>(a64_mode_stub(L)));
        a.br(D0);
        d1_vbase = false;
    }
    // An interrupt let through, perhaps, with the next instruction at `next` (the registers written back): taken where it
    // is, natively where the machine lets native code ask for it (free running), else out for the loop to ask.
    void leave_ee(u64 next) {
        if (free && native_modes()) {
            if (L.irq_hint) {
                a.movz(T0, 1, 0, false);
                a.str_off(T0, CPU, L.irq_hint, 1);
            }
            a.ldr_off(T0, CPU, L.msr, 8);
            full_pc(T1, next);
            return enter_mode();
        }
        store_pc(T0, next);
        a.mov_imm(T0, L.exit_ee);
        a.str_off(T0, RS, L.rs_exit, 1);
        leave();
    }
    // x15 out, before leaving native code or a call (which clobbers it). The exact layout's budget,
    // stored. Free running's count of what ran (run_state::count: native code's instructions and
    // its inline device accesses' cost, x15 counting down from 0 at each entry): added to the run
    // state's, D1 the scratch (the VR base is formed again after).
    void budget_out() {
        if (!free) {
            a.str_off(BUD, RS, L.rs_budget, 8);
            return;
        }
        if (!cycle_tally) return;
        a.ldr_off(D1, RS, L.rs_count, 8);
        a.add(D1, D1, BUD);
        a.str_off(D1, RS, L.rs_count, 8);
        d1_vbase = false;
    }
    // A device access done inline (a specialized cell, free running): its cost in the count (the
    // machine's path charges its own, in C).
    void device_count() {
        if (free && cycle_tally && L.device_cycles) a.sub_imm(BUD, BUD, L.device_cycles);
    }
    // ... and in again after a call: the budget reloaded; free running's count from 0.
    void budget_in() {
        if (!free) a.ldr_off(BUD, RS, L.rs_budget, 8);
        else if (cycle_tally) a.movz(BUD, 0, 0);
    }
    // XER[CA] from a host register holding 0 or 1. XER's word goes through a scratch the bit
    // isn't in (sraw and srad/sradi hand theirs over in T3).
    void set_ca(u32 bit) {
        use(USE_XER, true);
        const u32 x = bit == T3 ? T4 : T3;
        a.ldr_off(x, CPU, L.xer, 4);
        a.bfi(x, bit, 29, 1, false);
        a.str_off(x, CPU, L.xer, 4);
    }

    // The end of native code: to the block at a guest address (in D0 when dynamic), as the CI's
    // dispatch: the pc stored, its aperture slot's P loaded, [P-16] and [P-8] into x21 and x16.
    void dispatch_reg(bool check64) {
        a.str_off(D0, CPU, L.pc, 8);
        if (check64) {
            a.lsr_imm(T0, D0, 32);
            const u32 ok = a.cbz(T0, 0, true);
            u32 folded = ~0u;
            if (keyed) { // a key: dropped, where the chain folds PCs (ci::folds)
                a.ldr_off(T0, RS, L.rs_fold_pc, 1);
                const u32 no_fold = a.cbz(T0);
                a.mov_imm(T0, ~0xff'7fff'ffffull);
                a.tst(D0, T0);
                folded = a.b_cond(EQ);
                a.bind(no_fold, a.pos());
            }
            if (keyed && L.go_pc64) go_through(L.go_pc64);
            else {
                a.mov_imm(T0, L.exit_pc64);
                a.str_off(T0, RS, L.rs_exit, 1);
                leave();
            }
            a.bind(ok, a.pos());
            if (folded != ~0u) a.bind(folded, a.pos());
        }
        dispatch_tail();
    }
    // The aperture's slot for the pc in D0 (its low word: aperture + low word * 2, one add from the
    // pinned aperture), its P's [P-16] and [P-8] into x21 and x16, and on.
    void dispatch_tail() {
        if (free && cycle_tally) {
            // Free running: the count stays live in x15 into the target, entered 4 bytes in (a
            // direct block past its reset; any other entry a stub that adds it to the run state).
            a.add_uxtw(D1, AP, D0, 1);
            a.ldr_off(D1, D1, 0, 8);
            a.ldp(WIN, D0, D1, -16);
            a.add_imm(D0, D0, 4);
            a.br(D0);
            d1_vbase = false;
            return;
        }
        budget_out();
        a.add_uxtw(D1, AP, D0, 1);
        a.ldr_off(D1, D1, 0, 8);
        a.ldp(WIN, D0, D1, -16);
        a.br(D0);
    }
    // A static exit. To a block in the trace's first page (its code goes with this block's when the page does), or in another the
    // engine follows (trace::far_exits: it cuts the link where the code there goes, and drops this block where the mapping
    // changes), a link slot (rule 6): a `b` to the block's one way through the aperture (way_out) until the engine links it to
    // the target's native entry, which takes its own guard and charge. (From a trace's first segment into its own page alone
    // until 2026-12-28; the x86-64 tier's since 51a37fae8.) `absolute`: an absolute branch's target, which has no key: the PC's
    // goes (keyed code). `may_link` false: where the trace found the target's mapping changed.
    const trace *whole{};
    void dispatch(u64 target, bool may_tail = false, bool absolute = false, bool may_link = true) {
        // A branch's static exit to a side tail: on into its copy (compiled after the trace).
        if (may_tail && tails)
            for (u32 k = 0; k < tails->size(); ++k)
                if ((*tails)[k].ea == target) {
                    tail_jumps.push_back({a.b(), k});
                    return;
                }
        a.mov_imm(D0, target);
        a.str_off(D0, CPU, L.pc, keyed && !absolute ? 4 : 8);
        if (link_ok && may_link && !(keyed && absolute)) {
            const u32 at = static_cast<u32>(target & 0xfff);
            u32 physical = ~0u;
            if ((target >> 12) == (whole->segments[0].ea >> 12)) physical = (whole->segments[0].physical & ~0xfffu) | at;
            else
                for (const auto &[ea, there] : whole->far_exits)
                    if (ea == target) physical = there;
            if (looks_at_pages() && physical != ~0u && (target >> 12) != (whole->segments[0].ea >> 12)) {
                a.add_uxtw(D1, AP, D0, 1);
                a.ldr_off(D1, D1, 0, 8);
                a.ldr_off(T0, D1, 0, 8); // (code_tag; the miss record's 0)
                const u32 none = a.cbz(T0, 0, true);
                links.push_back({a.b(), target, physical});
                a.bind(none, a.pos());
                return dispatch_tail();
            }
            if (physical != ~0u) {
                links.push_back({a.b(), target, physical}); // (its target: way_out, at the end)
                return;
            }
        }
        dispatch_tail();
    }
    // The aperture's way for every link slot not linked, once in the block: the target in D0.
    u32 way_out() {
        if (links.empty()) return 0;
        const u32 at = a.pos();
        dispatch_tail();
        for (const auto &l : links) a.bind(l.offset, at);
        return at;
    }
    // ---- Exits out of the way ----
    // What a branch leaves the trace by, emitted at once (the registers' state is the branch's) and put aside, to go after the
    // trace's own code: that stays together, and passes no exit by a jump over it. (A third of a hot trace's code was exits, and
    // a fifth of native time in Far Cry 3 the wait for code after a jump.) `from`: the branch that goes there.
    struct piece {
        u32 from;
        std::vector<u32> code;
        std::vector<native_block::link> links; // their positions within the piece
        std::vector<std::pair<u32, u32>> tail_jumps;
    };
    std::vector<piece> pieces;
    u32 pieces_words{};
    template<class Exit> void aside(u32 from, Exit &&exit) {
        const u32 begin = a.pos();
        const size_t l = links.size(), t = tail_jumps.size(), others = refunds.size() + sites.size() + calls.size() + a.literal_q.size();
        exit();
        if (refunds.size() + sites.size() + calls.size() + a.literal_q.size() != others) __builtin_trap(); // (an exit has none: their positions would not follow)
        piece p{from, {a.w.begin() + begin, a.w.end()}, {links.begin() + static_cast<long>(l), links.end()}, {tail_jumps.begin() + static_cast<long>(t), tail_jumps.end()}};
        for (auto &x : p.links) x.offset -= begin;
        for (auto &x : p.tail_jumps) x.first -= begin;
        a.w.resize(begin);
        links.resize(l), tail_jumps.resize(t);
        pieces_words += static_cast<u32>(p.code.size());
        pieces.push_back(std::move(p));
        // XBOX360_JIT_EXITS_IN_LINE=1 (a test's): where they arise, jumped over.
        static const bool in_line = test_env("XBOX360_JIT_EXITS_IN_LINE") != nullptr;
        if (in_line) place_pieces(true);
    }
    void place_pieces(bool jumped_over) {
        if (pieces.empty()) return;
        const u32 over = jumped_over ? a.b() : 0;
        for (piece &p : pieces) {
            const u32 at = a.pos();
            a.w.insert(a.w.end(), p.code.begin(), p.code.end());
            for (auto &x : p.links) x.offset += at, links.push_back(x);
            for (auto &x : p.tail_jumps) x.first += at, tail_jumps.push_back(x);
            a.bind(p.from, at);
        }
        pieces.clear(), pieces_words = 0;
        if (jumped_over) a.bind(over, a.pos());
    }
    // Before each instruction: placed here where a tbz (+-8191 instructions) might not reach them later.
    void pieces_in_reach() {
        if (!pieces.empty() && a.pos() + pieces_words - pieces.front().from > 7000) place_pieces(true);
    }
