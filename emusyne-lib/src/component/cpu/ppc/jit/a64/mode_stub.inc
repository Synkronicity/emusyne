namespace {
// A load or store at any offset, x17 the scratch where the scaled form does not reach.
void far_load(buffer &a, u32 rt, u32 rn, u32 off, u32 size) {
    if (buffer::fits(size, off)) return a.ldr_off(rt, rn, off, size);
    a.mov_imm(D1, off);
    a.ldr_reg(rt, rn, D1, size);
}
void far_store(buffer &a, u32 rt, u32 rn, u32 off, u32 size) {
    if (buffer::fits(size, off)) return a.str_off(rt, rn, off, size);
    a.mov_imm(D1, off);
    a.str_reg(rt, rn, D1, size);
}
constexpr u64 SRR1_FROM_MSR = 0xffffffff80000000ull | 0x07c00000ull | 0xffffull;
// The MSR an interrupt is taken with (core::deliver), in place in `msr`: hypervisor state where the LPCR's `lpes` is 0
// (0: always), else as it was. Spends x1 and x17.
void interrupt_msr(buffer &a, const layout &L, u32 msr, u64 lpes) {
    constexpr u64 CLEARED = MSR_IR | MSR_DR | MSR_EE | MSR_RI | MSR_PR | MSR_FP | MSR_VEC | MSR_FE0 | MSR_FE1 | MSR_BE | MSR_SE | MSR_PMM;
    a.mov_imm(1, ~CLEARED);
    a.and_(msr, msr, 1);
    a.orr_imm(msr, msr, MSR_SF);
    if (lpes) {
        far_load(a, 1, CPU, L.shared, 8);
        far_load(a, 1, 1, L.sh_lpcr_now, 4);
        const u32 as_it_was = a.tbnz(1, static_cast<u32>(std::countr_zero(lpes)));
        a.orr_imm(msr, msr, MSR_HV);
        a.bind(as_it_was, a.pos());
    } else a.orr_imm(msr, msr, MSR_HV);
    const u32 supervisor = a.tbz(msr, static_cast<u32>(std::countr_zero(MSR_HV)));
    a.and_imm(msr, msr, ~MSR_LE);
    a.bind(supervisor, a.pos());
}
} // namespace

// A mode change (sc, rfid, hrfid, mtmsr, mtmsrd, an interrupt let through), what ci::engine::go_on does for one without
// leaving native code, as ppc_x64.cpp's mode_stub: the new MSR in x9 and PC in x10, every guest register in memory, the
// budget or count back in the run state. With MSR[EE] set and an interrupt perhaps pending (irq_hint), this thread's
// vectors are looked at as the machine does (external_check): the highest above its priority is taken here, the mode then
// the interrupt's. The mode's entry (mode_entry) gives its translation context, made this thread's as
// host_mmu::select_context makes it, its aperture and window, and the run state its FP and VMX bits want; then on by the
// dispatch. The decrementer's, and an entry not good (any more), go to C with the MSR and PC stored (h_go_ee, h_go_mode).
// A kick (AArch64's move x22 to the exit context, or arm the active run state's pages: ci::engine::kick_budget) may come
// anywhere in here: the run state gone on in is made this thread's active one and x22 before the kick flag is looked at,
// and a kick seen there ends the chain; one after it finds x22 the active state, and the next block's guard leaves.
void *a64_mode_stub(const layout &L) {
    static void *const stub = [&L]() -> void * {
        buffer a;
        // x9 the MSR, x10 the PC; x8 the mode's entry, x0 the contexts' step, x3 this thread's record, x4 the context,
        // x5 the one it had, x6 the host thread's state, x7 the window, x2 the run state gone on in.
        constexpr u32 MSR = T0, PC = T1, E = 8, STEP = 0, REC = 3, CTX = 4, WAS = 5, TH = 6, WINDOW = 7, TO = 2;
        std::vector<u32> slow, slow_ee, closed, moved_since, kicked;
        const auto at = [](size_t offset) { return static_cast<u32>(offset); };
        const auto through = [&](void *p) {
            a.mov_imm(D1, reinterpret_cast<u64>(p));
            a.ldp(WIN, D0, D1, -16);
            a.br(D0);
        };
        const u32 top = a.pos();
        far_store(a, MSR, CPU, L.msr, 8);
        far_store(a, PC, CPU, L.pc, 8);
        closed.push_back(a.tbz(MSR, static_cast<u32>(std::countr_zero(MSR_EE))));
        if (L.irq_hint) {
            far_load(a, T2, CPU, L.irq_hint, 1);
            closed.push_back(a.cbz(T2));
            far_load(a, 0, CPU, L.irq_pending, 8);
            slow_ee.push_back(a.cbz(0, 0, true));
            // The hint cleared first (a full barrier), then what it stands for looked at: whatever comes after sets it again.
            far_store(a, ZR, CPU, L.irq_hint, 1);
            a.dmb_ish();
            far_load(a, T2, CPU, L.dec_pending, 1);
            slow_ee.push_back(a.cbnz(T2)); // (which sets it)
            a.ldr_off(T2, 0, 0, 8); // the vectors pending, low; those held back, high
            a.lsr_imm(T3, T2, 32);
            a.bic(T2, T2, T3, false);
            a.and_imm(T2, T2, 0xfffffffeu, false);
            closed.push_back(a.cbz(T2));
            a.clz(T3, T2, false);
            a.movz(T4, 31, 0, false);
            a.sub(T3, T4, T3, false); // the highest vector's number
            a.cmp_imm(T3, 31, false);
            closed.push_back(a.b_cond(EQ));
            a.lsl_imm(T4, T3, 2, false);
            far_load(a, 0, CPU, L.irq_priority, 8);
            a.ldr_off(1, 0, 0, 1);
            a.cmp(T4, 1, false);
            closed.push_back(a.b_cond(LS));
            // Taken (core::take_external_interrupt).
            a.movz(1, 1, 0, false);
            far_store(a, 1, CPU, L.irq_hint, 1);
            far_load(a, 0, CPU, L.irq_counts, 8);
            a.add(0, 0, T3, true, 3);
            a.ldr_off(1, 0, 0, 8);
            a.add_imm(1, 1, 1);
            a.str_off(1, 0, 0, 8);
            far_store(a, PC, CPU, L.srr0, 8);
            a.mov_imm(1, SRR1_FROM_MSR);
            a.and_(1, 1, MSR);
            far_store(a, 1, CPU, L.srr1, 8);
            interrupt_msr(a, L, MSR, LPCR_LPES0);
            far_load(a, 1, CPU, L.interrupts_taken, 8);
            a.add_imm(1, 1, 1);
            far_store(a, 1, CPU, L.interrupts_taken, 8);
            a.movz(PC, 0x500, 0);
            a.bind(a.b(), top); // (EE clear now)
        } else slow_ee.push_back(a.b());
        for (const u32 from : closed) a.bind(from, a.pos());
        // The mode's entry in x8: SF 63, HV 60, PR 14, IR 5, DR 4.
        a.lsr_imm(T2, MSR, 59), a.and_imm(T2, T2, 16);
        a.lsr_imm(T3, MSR, 57), a.and_imm(T3, T3, 8), a.orr(T2, T2, T3);
        a.lsr_imm(T3, MSR, 12), a.and_imm(T3, T3, 4), a.orr(T2, T2, T3);
        a.lsr_imm(T3, MSR, 4), a.and_imm(T3, T3, 3), a.orr(T2, T2, T3);
        far_load(a, E, CPU, L.modes, 8);
        slow.push_back(a.cbz(E, 0, true)); // (none: a test harness's core)
        a.add(E, E, T2, true, MODE_ENTRY_SHIFT);
        // Good still?
        a.mov_imm(STEP, reinterpret_cast<u64>(L.contexts_moved));
        a.ldr_off(1, STEP, 0, 8);
        a.ldr_off(T2, E, at(offsetof(mode_entry, moved)), 8);
        a.cmp(1, T2);
        slow.push_back(a.b_cond(NE));
        a.ldr_off(1, E, at(offsetof(mode_entry, changes_at)), 8);
        a.ldr_off(1, 1, 0, 8);
        a.ldr_off(T2, E, at(offsetof(mode_entry, changes)), 8);
        a.cmp(1, T2);
        slow.push_back(a.b_cond(NE));
        a.ldr_off(1, E, at(offsetof(mode_entry, stale_at)), 8);
        a.ldr_off(1, 1, 0, 1);
        slow.push_back(a.cbnz(1));
        // A PC above 4 GB: a key, where this mode folds one.
        a.lsr_imm(1, PC, 32);
        const u32 plain = a.cbz(1, 0, true);
        a.ldr_off(1, E, at(offsetof(mode_entry, fold_here)), 1);
        slow.push_back(a.cbz(1));
        a.mov_imm(1, ~0xff'7fff'ffffull);
        a.tst(PC, 1);
        slow.push_back(a.b_cond(NE));
        a.bind(plain, a.pos());
        // The context.
        a.ldr_off(REC, E, at(offsetof(mode_entry, record)), 8);
        a.ldr_off(CTX, E, at(offsetof(mode_entry, context)), 8);
        a.ldr_off(WAS, REC, 0, 8);
        a.cmp(WAS, CTX);
        const u32 same = a.b_cond(EQ);
        a.str_off(CTX, REC, 0, 8);
        a.dmb_ish(); // (this thread's the context's now: then whether one was given another key meanwhile)
        a.ldr_off(1, STEP, 0, 8);
        a.ldr_off(T2, E, at(offsetof(mode_entry, moved)), 8);
        a.cmp(1, T2);
        moved_since.push_back(a.b_cond(NE));
        for (u32 k = 0; k < sizeof(mode_entry::mirrors); k += 16)
            a.ldp(1, T2, E, static_cast<i32>(offsetof(mode_entry, mirrors) + k)), a.stp(1, T2, REC, static_cast<i32>(8 + k));
        a.mov_imm(1, reinterpret_cast<u64>(L.context_clock));
        a.ldr_off(1, 1, 0, 8);
        a.ldr_off(T2, E, at(offsetof(mode_entry, last_use)), 8);
        a.str_off(1, T2, 0, 8);
        a.bind(same, a.pos());
        // The host thread's state.
        a.ldr_off(TH, E, at(offsetof(mode_entry, thread)), 8);
        a.ldr_off(1, E, at(offsetof(mode_entry, key)), 8);
        far_store(a, 1, TH, L.th_key, 8);
        a.ldr_off(AP, E, at(offsetof(mode_entry, aperture)), 8);
        far_store(a, AP, TH, L.th_aperture, 8);
        a.ldr_off(WINDOW, E, at(offsetof(mode_entry, window)), 8);
        far_store(a, WINDOW, TH, L.th_window, 8);
        far_load(a, 1, TH, L.th_native_modes, 8);
        a.add_imm(1, 1, 1);
        far_store(a, 1, TH, L.th_native_modes, 8);
        // FPSCR[RN] other than the one the host's FPCR is in (mtfsf): the FPCR in it, FPCR.RMode (bits 22-23: nearest, up, down,
        // zero) from RN (nearest, zero, up, down), and the thread's record of both (ci::engine::enter's, chain_fpcr_back's).
        if (L.th_rounding) {
            far_load(a, T2, CPU, L.fpscr, 4);
            a.and_imm(T2, T2, 3, false);
            far_load(a, 1, TH, L.th_rounding, 4);
            a.cmp(T2, 1, false);
            const u32 same_rn = a.b_cond(EQ);
            far_store(a, T2, TH, L.th_rounding, 4);
            a.movz(T3, 0x9c, 0, false); // RMode of RN 3, 2, 1, 0: 10 01 11 00
            a.lsl_imm(T2, T2, 1, false);
            a.lsrv(T3, T3, T2, false);
            a.and_imm(T3, T3, 3, false);
            far_load(a, 1, TH, L.th_fpcr, 8);
            a.and_imm(1, 1, ~(3ull << 22));
            a.orr(1, 1, T3, true, 0, 22);
            far_store(a, 1, TH, L.th_fpcr, 8);
            a.msr_fpcr(1);
            a.bind(same_rn, a.pos());
        }
        // The run state: w1 = FP off | VMX off << 1 (ci::fp_off and vec_off).
        a.lsr_imm(1, MSR, static_cast<u32>(std::countr_zero(MSR_FP)));
        a.mvn(1, 1, false);
        a.and_imm(1, 1, 1, false);
        far_load(a, T2, CPU, L.fpscr, 4);
        a.tst_imm(T2, L.fp_off_bits, false);
        a.cset(T2, NE);
        a.orr(1, 1, T2, false);
        a.lsr_imm(T2, MSR, 9, false); // MSR[VEC] at VSCR[NJ]'s bit
        far_load(a, T3, CPU, L.vscr, 4);
        a.and_(T2, T2, T3, false);
        a.mvn(T2, T2, false);
        a.lsr_imm(T2, T2, 16, false);
        a.and_imm(T2, T2, 1, false);
        a.orr(1, 1, T2, false, 0, 1);
        a.add(TO, E, 1, true, 3);
        a.ldr_off(TO, TO, at(offsetof(mode_entry, states)), 8);
        // Its place in the new mode, before it is the chain's (a kick copies the active one whole).
        far_store(a, ZR, TO, L.rs_at, 8);
        far_store(a, AP, TO, L.rs_aperture, 8);
        far_store(a, WINDOW, TO, L.rs_window, 8);
        a.ldr_off(1, E, at(offsetof(mode_entry, fold)), 2);
        far_store(a, 1, TO, L.rs_fold, 2);
        a.cmp(TO, RS);
        const u32 keep = a.b_cond(EQ);
        for (const u32 field : {L.rs_budget, L.rs_ram, L.rs_m, RS_ENTRY_SP, RS_ENTRY_LR}) far_load(a, 1, RS, field, 8), far_store(a, 1, TO, field, 8);
        far_store(a, ZR, TO, L.rs_exit, 1);
        far_store(a, ZR, TO, L.rs_left_op, 4);
        far_store(a, TO, TH, L.th_active, 8);
        far_store(a, TO, TH, L.th_last, 8);
        a.mov(RS, TO);
        a.bind(keep, a.pos());
        // A kick since the chain was entered, or in here: out to the run loop, in the new mode.
        far_load(a, 1, TH, L.th_kicked, 1);
        kicked.push_back(a.cbnz(1));
        // The dispatch.
        a.add_uxtw(D1, AP, PC, 1);
        a.ldr_off(D1, D1, 0, 8);
        a.ldp(WIN, D0, D1, -16);
        a.br(D0);

        for (const u32 from : kicked) a.bind(from, a.pos());
        a.movz(1, L.exit_mode, 0, false);
        far_store(a, 1, RS, L.rs_exit, 1);
        a.ret();
        for (const u32 from : moved_since) a.bind(from, a.pos());
        a.str_off(WAS, REC, 0, 8);
        for (const u32 from : slow) a.bind(from, a.pos());
        through(L.go_mode);
        for (const u32 from : slow_ee) a.bind(from, a.pos());
        through(L.go_ee);
        return pool_keep(a.w.data(), a.w.size() * 4);
    }();
    return stub;
}
