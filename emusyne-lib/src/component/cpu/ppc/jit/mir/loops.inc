// A branch back to the trace's start: the first segment's charge (out at the start where it is
// spent), or free running the guard, 8 bytes into the page, with its site; then round to the head,
// the registers still in their variables (the head's dirty set is the loop's written).
void front::back_edge() {
    went_round = true;
    if (waits && free) hand_over(trace_start);
    // XBOX360_GUEST_PROFILE: the trace's address again at each round, as the direct tier's.
    if (L.profile) st(MIR_T_U32, L.profile_pc, cpu, KU(trace_start & 0xffffffffull));
    if (free && X86_HOST) {
        // x86-64: no MIR_FAULT_STORE yet; the same store, marked (its fault's handler resumes at the
        // unwind stub, as the exceptional edge's never-taken path would).
        // Its address with core::leave_ask added (word_kicks).
        const MIR_reg_t ask = ld(MIR_T_I64, L.leave, cpu);
        const u32 id = site(0);
        I2(MIR_MOV, marked(MIR_new_mem_op(ctx, MIR_T_I64, 4096 * page + 8, rs, ask, 1), id), R(ask));
        keep_alive(id);
        // Free running keeps no budget (bud is not loaded): round to the head, as below.
        jmp(head);
        return;
    } else if (free) {
        const MIR_reg_t zero = op2(MIR_MOV, K(0));
        const u32 id = site(0);
        const MIR_label_t land = label();
        put(MIR_new_insn(ctx, MIR_FAULT_STORE, MIR_new_label_op(ctx, land),
                         marked(M(MIR_T_I64, 4096 * (1 + page) + 8, rs), id), R(zero)));
        keep_alive(id);
        const MIR_label_t go = label();
        jmp(go);
        bind(land);
        write_back();
        leave_with(L.exit_budget, trace_start); // never taken: the handler resumes at the stub
        bind(go);
        jmp(head);
        return;
    }
    const i64 n0 = counts.empty() ? 0 : counts[0];
    I3(MIR_SUB, R(bud), R(bud), K(n0));
    const MIR_label_t ok = label();
    br3(MIR_BGE, ok, R(bud), K(0));
    I3(MIR_ADD, R(bud), R(bud), K(n0));
    write_back();
    leave_with(L.exit_budget, trace_start);
    bind(ok);
    jmp(head);
}

// A spin hint's pauses (layout::spin_pause), for the hint met in a MIR block.
static u64 spin_pauses(u64 count) {
    for (; count; --count) {
#if defined(__x86_64__)
        __builtin_ia32_pause();
#endif
    }
    return 0;
}

// Where the machine says this thread's sibling on its host thread has work (core::spin_yield), out at `at` with the
// chunk ended, 2 noted for the machine, so the sibling runs rather than this spinning out its slice. Else nothing.
void front::hand_over(u64 at) {
    if (!L.spin_yield) return;
    const MIR_label_t stay = label();
    br3(MIR_BNE, stay, R(ld(MIR_T_U8, L.spin_yield, cpu)), K(1));
    st(MIR_T_U8, L.spin_yield, cpu, K(2));
    write_back();
    leave_with(L.exit_event, at);
    bind(stay);
}

// Whether a loop's trace only waits for another thread's store (or for time to pass): loads, compares, integer work and
// branches, no register's value kept from one round to the next. CoD2's main thread waits so for its render thread
// (0x82380114: lwz, cmpwi, bne), 5-11% of its time, its sibling's turn wanting the host thread.
static bool waits_only(const trace &t) {
    if (!t.loops) return false;
    struct use { u32 reads, writes; };
    std::vector<use> uses;
    for (const trace_segment &sg : t.segments)
        for (size_t i = 0; i < sg.words.size(); ++i) {
            const u32 op = sg.words[i], major = op >> 26, x = (op >> 1) & 0x3ff;
            const u32 d = 1u << f_rd(op), a = 1u << f_ra(op), b = 1u << f_rb(op), a0 = f_ra(op) ? a : 0;
            if (uses.size() >= 24 || (i < sg.io.size() && sg.io[i])) return false;
            use u{};
            switch (major) {
                case 10: case 11: u = {a, 0}; break;                                                   // cmpli, cmpi
                case 14: case 15: u = {a0, d}; break;                                                  // addi, addis
                case 16: if ((op & 1) || !((op >> 21) & 4)) return false; break;                       // bc on CR alone
                case 18: if (op & 1) return false; break;                                              // b
                case 19: if (x != 150) return false; break;                                            // isync
                case 20: u = {d | a, a}; break;                                                        // rlwimi
                case 21: case 24: case 25: case 26: case 27: case 28: case 29: u = {d, a}; break;      // rlwinm, ori ... andis.
                case 23: u = {d | b, a}; break;                                                        // rlwnm
                case 30: u = {d | (((op >> 2) & 7) == 3 ? a : 0) | (((op >> 4) & 1) ? b : 0), a}; break; // rld*
                case 32: case 34: case 40: case 42: u = {a0, d}; break;                                // lwz, lbz, lhz, lha
                case 58: if ((op & 3) == 1) return false; u = {a0, d}; break;                          // ld, lwa
                case 31:
                    switch (x) {
                        case 0: case 32: u = {a | b, 0}; break;                                        // cmp, cmpl
                        case 21: case 23: case 87: case 279: case 341: case 343: case 534: case 790: u = {a0 | b, d}; break; // loads
                        case 28: case 60: case 124: case 284: case 316: case 412: case 444: case 476: u = {d | b, a}; break; // logical
                        case 40: case 266: u = {a | b, d}; break;                                      // subf, add
                        case 26: case 58: case 922: case 954: case 986: u = {d, a}; break;             // cntlz*, exts*
                        case 598: case 854: break;                                                     // sync, eieio
                        case 339: case 371:                                                            // the time base
                            if (const u32 spr = ((op >> 16) & 31) | ((op >> 6) & 0x3e0); spr != 268 && spr != 269) return false;
                            u = {0, d};
                            break;
                        default: return false;
                    }
                    break;
                default: return false;
            }
            uses.push_back(u);
        }
    u32 all = 0, before = 0;
    for (const use &u : uses) all |= u.writes;
    for (const use &u : uses) {
        if (u.reads & all & ~before) return false;
        before |= u.writes;
    }
    return true;
}
