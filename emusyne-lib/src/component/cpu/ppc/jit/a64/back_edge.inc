    // A mid-block exit's refund of what it does not run (after instruction `last` of the segment),
    // patched once the count is known (free running: to its count, where the cycle tally keeps one).
    void refund(u32 last) {
        if (free && !cycle_tally) return;
        refunds.push_back({a.pos(), last, seg});
        a.add_imm(BUD, BUD, 0);
    }

    enum class result { done, end_before, end_after, follow };
    // A branch back to the trace's start: the registers to memory, the guard, the first segment's
    // charge (leaving at its start where the budget is spent), and on at the trace's entry.
    void back_edge() {
        // A pending CR field's byte first (the loop's head is compiled with none pending).
        cr_store();
        // Round in the head's state (its registers where it holds them, none dirty it does not
        // hold dirty): no stores or loads.
        bool keep = loop_keep && !(dirty & ~head_dirty);
        for (u32 r = 0; keep && r < 32; ++r)
            if ((head_loaded >> r & 1) && (host[r] != head_host[r] || !(loaded >> r & 1))) keep = false;
        if (!keep) write_back();
        else vflush(); // the loop's head starts with no VR cached
        if (L.census) {
            a.ldr_off(T0, RS, L.rs_native, 8);
            back_census.push_back(a.pos());
            a.add_imm(T0, T0, 0);
            a.str_off(T0, RS, L.rs_native, 8);
            // Its round (the block from the code's header, OWNER_BEFORE_CODE bytes before the first instruction).
            a.adr(T1, -static_cast<i32>(a.pos() * 4 + OWNER_BEFORE_CODE));
            a.ldr_off(T1, T1, 0, 8);
            a.ldr_off(T2, T1, rounds_offset(), 8);
            a.add_imm(T2, T2, 1);
            a.str_off(T2, T1, rounds_offset(), 8);
        }
        if (L.profile) {
            a.mov_imm(T0, trace_start & 0xffffffffu);
            a.str_off(T0, CPU, L.profile_pc, 4);
        }
        went_round = true;
        if (free) {
            // Free running: the block's guard (its page patched in at the end), as at its entry. A
            // kick's armed page stops the loop here, at its start, the registers it holds back to
            // memory by the handler from this site's map.
            note_site(0);
            back_guards.push_back(a.pos());
            a.str_off(ZR, RS, 4096 * (1 + G_EVENT) + 8, 8);
            // The round's count, after the guard (an event there leaves before the round runs).
            if (cycle_tally) back_counts.push_back(a.pos()), a.sub_imm(BUD, BUD, 0);
            const u32 jump = a.b();
            a.bind(jump, keep ? loop_label : loop_pre);
            return;
        }
        // No guard here: the context a guard checks cannot change inside a chain (what changes
        // MSR[FP/VEC], FPSCR[NI] or VSCR[NJ] ends it), and events take the budget (the charge
        // below).
        back_charges.push_back(a.pos());
        a.subs_imm(BUD, BUD, 0);
        const u32 ok = a.b_cond(PL);
        back_refunds.push_back(a.pos()); // spent: the charge given back, out at the loop's start
        a.add_imm(BUD, BUD, 0);
        if (keep) write_back();
        store_pc(T0, trace_start);
        a.mov_imm(T0, L.exit_budget);
        a.str_off(T0, RS, L.rs_exit, 1);
        leave();
        a.bind(ok, a.pos());
        const u32 jump = a.b();
        a.bind(jump, keep ? loop_label : loop_pre);
    }
    // One instruction; end_before where it has no emitter (or no room).
    result emit(u32 op, u64 cia, u32 index);
