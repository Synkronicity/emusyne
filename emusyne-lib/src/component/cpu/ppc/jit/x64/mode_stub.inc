// The MSR an interrupt is taken with (core::deliver) in rcx, from the old one in rax: hypervisor state where the LPCR's `lpes` is 0
// (0: always), else as it was. Spends rdx.
void interrupt_msr(assembler &a, const layout &L, u64 lpes) {
    constexpr u64 CLEARED = MSR_IR | MSR_DR | MSR_EE | MSR_RI | MSR_PR | MSR_FP | MSR_VEC | MSR_FE0 | MSR_FE1 | MSR_BE | MSR_SE | MSR_PMM;
    a.mov_imm(RCX, ~CLEARED);
    a.alu(AND, true, RCX, RAX);
    a.mov_imm(RAX, MSR_SF | MSR_HV);
    if (lpes) {
        a.mov(true, RDX, at(CPU, L.shared));
        a.testi(false, at(RDX, L.sh_lpcr_now), static_cast<u32>(lpes));
        const u32 always = a.jcc8(CC_E);
        a.mov_imm(RAX, MSR_SF);
        a.bind8(always);
    }
    a.alu(OR, true, RCX, RAX);
    a.bt(true, RCX, std::countr_zero(MSR_HV));
    const u32 supervisor = a.jcc8(CC_AE);
    a.alui(AND, true, RCX, ~static_cast<i32>(MSR_LE));
    a.bind8(supervisor);
}
constexpr u64 SRR1_FROM_MSR = 0xffffffff80000000ull | 0x07c00000ull | 0xffffull;

// A mode change (sc, rfid, hrfid, mtmsr, mtmsrd), what ci::engine::go_on does for one without leaving native code: the new MSR
// in rcx and PC in rdx, every guest register in memory (the exact layout's budget in the run state). The mode's entry
// (mode_entry) gives its translation context, made this thread's as host_mmu::select_context makes it, its aperture and window,
// and the run state its FP and VMX bits want; then on by the dispatch. With MSR[EE] set and an interrupt perhaps pending
// (irq_hint), this thread's vectors are looked at as the machine does (external_check): the highest above its priority is taken
// here, the mode then the interrupt's. The decrementer's, and an entry not good (any more), go to C with the MSR and PC stored.
// The next block's entry has the guard that lets a kick in.
void *mode_stub(const layout &L) {
    static void *const stub = [&L]() -> void * {
        assembler a;
        label slow, slow_ee, moved_since, top, closed;
        const auto e = [](size_t offset) { return at(R8, static_cast<u32>(offset)); };
        const auto through = [&](void *p) {
            a.mov_imm(RCX, reinterpret_cast<u64>(p));
            a.mov(true, WIN, at(RCX, static_cast<u32>(-16)));
            a.jmp_to(at(RCX, static_cast<u32>(-8)));
        };
        a.bind(top);
        a.store(true, at(CPU, L.msr), RCX);
        a.store(true, at(CPU, L.pc), RDX);
        a.testi(false, RCX, static_cast<u32>(MSR_EE));
        if (L.irq_hint) {
            a.jcc(CC_E, closed);
            a.alui8(CMP, at(CPU, L.irq_hint), 0);
            a.jcc(CC_E, closed);
            a.mov(true, R8, at(CPU, L.irq_pending));
            a.test(true, R8, R8);
            a.jcc(CC_E, slow_ee);
            // The hint cleared first (a full barrier), then what it stands for looked at: whatever comes after sets it again.
            a.mov_imm(RAX, 0);
            a.op(0, 0, 0x86, false, RAX, at(CPU, L.irq_hint), 0, true); // xchg, a byte
            a.alui8(CMP, at(CPU, L.dec_pending), 0);
            a.jcc(CC_NE, slow_ee); // (which sets it)
            a.mov(true, RAX, at(R8));
            a.rorx(true, R9, RAX, 32);
            a.andn(false, RAX, R9, RAX);
            a.alui(AND, false, RAX, -2);
            a.jcc(CC_E, closed);
            a.lzcnt(false, R9, RAX);
            a.alui(XOR, false, R9, 31); // the highest vector's number
            a.alui(CMP, false, R9, 31);
            a.jcc(CC_E, closed);
            a.mov(false, R10, R9), a.shi(SHL, false, R10, 2);
            a.mov(true, R8, at(CPU, L.irq_priority));
            a.movzx8(RAX, at(R8));
            a.alu(CMP, false, R10, RAX);
            a.jcc(CC_BE, closed);
            // Taken (core::take_external_interrupt).
            a.store_imm8(at(CPU, L.irq_hint), 1);
            a.mov(true, R8, at(CPU, L.irq_counts));
            a.alui(ADD, true, at(R8, R9, 3, 0), 1);
            a.store(true, at(CPU, L.srr0), RDX);
            a.mov(true, RAX, RCX);
            a.mov_imm(RCX, SRR1_FROM_MSR);
            a.alu(AND, true, RCX, RAX);
            a.store(true, at(CPU, L.srr1), RCX);
            interrupt_msr(a, L, LPCR_LPES0);
            a.alui(ADD, true, at(CPU, L.interrupts_taken), 1);
            a.mov_imm(RDX, 0x500);
            a.jmp(top); // (EE clear now)
            a.bind(closed);
        } else a.jcc(CC_NE, slow_ee);
        // The mode's entry in r8: SF 63, HV 60, PR 14, IR 5, DR 4.
        a.rorx(true, RAX, RCX, 59), a.alui(AND, false, RAX, 16);
        a.rorx(true, R8, RCX, 57), a.alui(AND, false, R8, 8), a.alu(OR, false, RAX, R8);
        a.rorx(true, R8, RCX, 12), a.alui(AND, false, R8, 4), a.alu(OR, false, RAX, R8);
        a.rorx(true, R8, RCX, 4), a.alui(AND, false, R8, 3), a.alu(OR, false, RAX, R8);
        a.shi(SHL, false, RAX, MODE_ENTRY_SHIFT);
        a.mov(true, R8, at(CPU, L.modes));
        a.test(true, R8, R8); // (none: a test harness's core)
        a.jcc(CC_E, slow);
        a.alu(ADD, true, R8, RAX);
        // Good still?
        a.mov_imm(R9, reinterpret_cast<u64>(L.contexts_moved));
        a.mov(true, RAX, at(R9));
        a.alu(CMP, true, RAX, e(offsetof(mode_entry, moved)));
        a.jcc(CC_NE, slow);
        a.mov(true, R10, e(offsetof(mode_entry, changes_at)));
        a.mov(true, RAX, at(R10));
        a.alu(CMP, true, RAX, e(offsetof(mode_entry, changes)));
        a.jcc(CC_NE, slow);
        a.mov(true, R10, e(offsetof(mode_entry, stale_at)));
        a.alui8(CMP, at(R10), 0);
        a.jcc(CC_NE, slow);
        // A PC above 4 GB: a key, where this mode folds one.
        a.mov(true, RAX, RDX);
        a.shi(SHR, true, RAX, 32);
        const u32 plain = a.jcc8(CC_E);
        a.alui8(CMP, e(offsetof(mode_entry, fold_here)), 0);
        a.jcc(CC_E, slow);
        a.mov_imm(RAX, ~0xff'7fff'ffffull);
        a.test(true, RAX, RDX);
        a.jcc(CC_NE, slow);
        a.bind8(plain);
        // The context.
        a.mov(true, R10, e(offsetof(mode_entry, record)));
        a.mov(true, R11, e(offsetof(mode_entry, context)));
        a.mov(true, RSI, at(R10));
        a.alu(CMP, true, RSI, R11);
        label same;
        a.jcc(CC_E, same);
        a.op(0, 0, 0x87, true, R11, at(R10)); // xchg
        a.mov(true, RAX, at(R9));
        a.alu(CMP, true, RAX, e(offsetof(mode_entry, moved)));
        a.jcc(CC_NE, moved_since);
        for (u32 k = 0; k < sizeof(mode_entry::mirrors); k += 16)
            a.vload(0, e(offsetof(mode_entry, mirrors) + k)), a.vstore(at(R10, 8 + k), 0);
        a.mov_imm(RAX, reinterpret_cast<u64>(L.context_clock));
        a.mov(true, RAX, at(RAX));
        a.mov(true, RSI, e(offsetof(mode_entry, last_use)));
        a.store(true, at(RSI), RAX);
        a.bind(same);
        // The host thread's state.
        a.mov(true, R11, e(offsetof(mode_entry, thread)));
        a.mov(true, RAX, e(offsetof(mode_entry, key)));
        a.store(true, at(R11, L.th_key), RAX);
        a.mov(true, AP, e(offsetof(mode_entry, aperture)));
        a.store(true, at(R11, L.th_aperture), AP);
        a.mov(true, RSI, e(offsetof(mode_entry, window)));
        a.store(true, at(R11, L.th_window), RSI);
        a.alui(ADD, true, at(R11, L.th_native_modes), 1);
        // The run state: edi = FP off | VMX off << 1 (ci::fp_off and vec_off).
        a.mov(false, RDI, RCX), a.not_(false, RDI), a.shi(SHR, false, RDI, 13), a.alui(AND, false, RDI, 1);
        a.mov(false, RAX, at(CPU, L.fpscr)), a.alui(AND, false, RAX, static_cast<i32>(L.fp_off_bits));
        a.alui(ADD, false, RAX, 7), a.shi(SHR, false, RAX, 3), a.alu(OR, false, RDI, RAX); // 1 where any is set
        a.mov(false, RAX, RCX), a.shi(SHR, false, RAX, 9);  // MSR[VEC] at VSCR[NJ]'s bit
        a.alu(AND, false, RAX, at(CPU, L.vscr)), a.not_(false, RAX);
        a.shi(SHR, false, RAX, 16), a.alui(AND, false, RAX, 1);
        a.lea(false, RDI, at(RDI, RAX, 1, 0));
        a.mov(true, R9, at(R8, RDI, 3, static_cast<i32>(offsetof(mode_entry, states))));
        a.alu(CMP, true, R9, RS);
        label keep;
        a.jcc(CC_E, keep);
        for (u32 field : {L.rs_budget, L.rs_ram, L.rs_m, RS_ENTRY_SP, RS_ENTRY_LR}) a.mov(true, RAX, at(RS, field)), a.store(true, at(R9, field), RAX);
        a.store_imm8(at(R9, L.rs_exit), 0);
        a.store_imm(false, at(R9, L.rs_left_op), 0);
        a.store(true, at(R11, L.th_active), R9);
        a.store(true, at(R11, L.th_last), R9);
        a.mov(true, RS, R9);
        a.bind(keep);
        a.store_imm(true, at(RS, L.rs_at), 0);
        a.store(true, at(RS, L.rs_aperture), AP);
        a.store(true, at(RS, L.rs_window), RSI);
        if (g_window_segment != window_segment::none) a.write_base(g_window_segment == window_segment::gs, RSI);
        a.movzx16(RAX, e(offsetof(mode_entry, fold)));
        a.store16(at(RS, L.rs_fold), RAX);
        // The dispatch.
        a.mov(false, RAX, RDX);
        a.mov(true, RCX, at(AP, RAX, 1, 0));
        a.mov(true, WIN, at(RCX, static_cast<u32>(-16)));
        a.jmp_to(at(RCX, static_cast<u32>(-8)));

        a.bind(moved_since);
        a.store(true, at(R10), RSI);
        a.bind(slow);
        through(L.go_mode);
        a.bind(slow_ee);
        through(L.go_ee);
        return a.too_far ? nullptr : pool_keep(a.b.data(), a.b.size());
    }();
    return stub;
}
