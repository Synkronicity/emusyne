// The JIT's layout from a real core and run state, as engine::run takes it (and a test harness):
// every field's offset, the exits, the helpers; ready where each field is within its access's
// reach and the host gave a code pool (else it says why).
jit::layout make_layout(core &c, run_state &rs, bool guards, bool census, bool profile) {
    const auto at = [&](const void *field) {
        return static_cast<u32>(reinterpret_cast<const u8 *>(field) - reinterpret_cast<const u8 *>(&c));
    };
    const auto rs_at = [&](const void *field) {
        return static_cast<u32>(reinterpret_cast<const u8 *>(field) - reinterpret_cast<const u8 *>(&rs));
    };
    jit::layout L{};
    L.gpr = at(&c.regs.gpr[0]), L.pc = at(&c.regs.pc), L.lr = at(&c.regs.lr), L.ctr = at(&c.regs.ctr), L.msr = at(&c.regs.msr);
    L.crf = at(&c.regs.crf[0]), L.xer = at(&c.regs.xer), L.shared = at(&c.shared);
    L.tb = static_cast<u32>(reinterpret_cast<const u8 *>(&c.shared->tb) - reinterpret_cast<const u8 *>(c.shared));
    L.tb_seen = at(&c.tb_seen);
    L.fpr = at(&c.regs.fpr[0]), L.fpscr = at(&c.regs.fpscr), L.vr = at(&c.regs.vr[0]);
    L.vscr = at(&c.regs.vscr);
    if (L.vscr % 4 || L.vscr >= 16384) L.vscr = 0;
    L.reserve_ea = at(&c.regs.reserve_ea), L.reserve_value = at(&c.regs.reserve_value), L.reserved = at(&c.regs.reserved);
    L.dsisr = at(&c.regs.dsisr), L.dar = at(&c.regs.dar), L.dec = at(&c.regs.dec), L.srr0 = at(&c.regs.srr0);
    L.srr1 = at(&c.regs.srr1), L.sprg = at(&c.regs.sprg[0]), L.pvr = at(&c.pvr), L.hsprg = at(&c.regs.hsprg[0]);
    L.hsrr0 = at(&c.regs.hsrr0), L.hsrr1 = at(&c.regs.hsrr1);
    L.hrmor_staged = static_cast<u32>(reinterpret_cast<const u8 *>(&c.shared->hrmor_staged) - reinterpret_cast<const u8 *>(c.shared));
    if (L.shared % 8) L.hrmor_staged = ~0u;
    L.tlb_access = at(&c.regs.tlb_access[0]);
    if (L.tlb_access % 8) L.tlb_access = 0;
    if (!(L.shared % 8)) {
        const auto sh_at = [&](const void *field) {
            return static_cast<u32>(reinterpret_cast<const u8 *>(field) - reinterpret_cast<const u8 *>(c.shared));
        };
        L.sh_hid = sh_at(&c.shared->hid[0]), L.sh_lpcr = sh_at(&c.shared->lpcr), L.sh_lpidr = sh_at(&c.shared->lpidr);
        L.sh_tscr = sh_at(&c.shared->tscr), L.sh_ttr = sh_at(&c.shared->ttr);
    }
    // Only fields the scaled forms reach (a word or doubleword below 16 KB, a byte below 4 KB).
    for (u32 *f : {&L.reserve_ea, &L.reserve_value, &L.dsisr, &L.dar, &L.srr0, &L.srr1, &L.sprg, &L.hsprg, &L.hsrr0, &L.hsrr1})
        if (*f % 8 || *f >= 16384) *f = 0;
    for (u32 *f : {&L.dec, &L.pvr})
        if (*f % 4 || *f >= 16384) *f = 0;
    if (L.reserved >= 4096 || !L.reserve_ea || !L.reserve_value) L.reserve_ea = L.reserve_value = L.reserved = 0;
    L.guards = guards && L.fpr + 256 < 32768 && L.fpscr < 16384 && L.vr + 128 * 16 < 65536;
    L.rs_budget = rs_at(&rs.budget), L.rs_aperture = rs_at(&rs.aperture), L.rs_window = rs_at(&rs.window);
    L.rs_exit = rs_at(&rs.exit), L.rs_fold = rs_at(&rs.fold), L.rs_fold_pc = rs_at(&rs.fold_pc);
    L.rs_spill = rs_at(&rs.spill[0]);
    L.rs_thread = rs_at(&rs.thread);
    L.rs_native = rs_at(&rs.native);
    L.rs_calls = rs_at(&rs.calls[0]);
    L.rs_count = rs_at(&rs.count);
    if (const char *dc = test_env("XBOX360_DEVICE_CYCLES")) device_cycles = static_cast<u32>(std::strtoul(dc, nullptr, 10));
    device_cycles = std::min<u32>(device_cycles, 4095);
    L.device_cycles = device_cycles;
    L.census = census && L.rs_native % 8 == 0 && L.rs_native < 32768 && jit::executions_offset() % 8 == 0 &&
               jit::executions_offset() < 32768 && L.rs_calls % 8 == 0 && L.rs_calls + 32 < 32768 &&
               jit::rounds_offset() % 8 == 0 && jit::rounds_offset() < 32768;
    L.profile_pc = at(&c.profile_pc);
    L.irq_hint = at(&c.irq_hint);
    // XBOX360_JIT_EE_EXIT=1: native mtmsrd leaves at every EE set, as before the hint.
    if (L.irq_hint >= 4096 || test_env("XBOX360_JIT_EE_EXIT")) L.irq_hint = 0;
    // XBOX360_NO_SPIN_YIELD=1: native code never leaves at the spin hint.
    L.spin_yield = at(&c.spin_yield);
    if (L.spin_yield >= 4096 || test_env("XBOX360_NO_SPIN_YIELD")) L.spin_yield = 0;
    // Noted only for the machine's real-time report (XBOX360_RT_STATS): without it the hints compile to nothing.
    L.smt_priority = test_env("XBOX360_RT_STATS") ? at(&c.smt_priority) : 0;
    if (L.smt_priority >= 4096) L.smt_priority = 0;
    L.leave = at(&c.leave_ask);
    // XBOX360_RETURN_NOTES=1: a return jumps to the code its call noted; =2: checked against the aperture too. Otherwise by the
    // aperture: the notes' code, ~50 bytes a call, cost a host of 4 MB L3 3% more cycles a picture in Tomb Raider than they saved.
    if (const char *notes = test_env("XBOX360_RETURN_NOTES"); notes && notes[0] != '0' && jit::x64_tier() && jit::by_table_stub())
        L.notes = at(&c.notes[0]), L.note_at = at(&c.note_at);
    L.profile = profile && L.profile_pc % 4 == 0 && L.profile_pc < 16384;
    if (profile && !L.profile) std::fprintf(stderr, "[ppc-jit] XBOX360_GUEST_PROFILE: core::profile_pc out of reach (%u)\n", L.profile_pc);
    L.exit_budget = static_cast<u8>(exit_kind::budget), L.exit_pc64 = static_cast<u8>(exit_kind::pc64);
    if (engine::in_place()) L.go_pc64 = engine::go_pc64_p(), L.go_ee = engine::go_ee_p();
    // Mode changes in native code. XBOX360_JIT_MODES=0 (a test switch): the cached interpreter's, through C. Not where each is
    // to be seen (the hypervisor call trace, the TLB's census).
    L.interrupts_taken = at(&c.interrupts_taken);
    L.sh_lpcr_now = static_cast<u32>(reinterpret_cast<const u8 *>(&c.shared->lpcr) - reinterpret_cast<const u8 *>(c.shared));
    L.rs_ram = rs_at(&rs.ram), L.rs_m = rs_at(&rs.m), L.rs_at = rs_at(&rs.at), L.rs_left_op = rs_at(&rs.left_op);
    L.th_key = offsetof(engine_thread_state, key), L.th_aperture = offsetof(engine_thread_state, aperture);
    L.th_window = offsetof(engine_thread_state, window), L.th_active = offsetof(engine_thread_state, active);
    L.th_last = offsetof(engine_thread_state, last), L.th_native_modes = offsetof(engine_thread_state, hot) + offsetof(hot_counters, native_modes);
    L.th_kicked = offsetof(engine_thread_state, kicked);
    L.fp_off_bits = rn_off() ? 7 : 4;
#if defined(__aarch64__) || defined(__x86_64__)
    if (!rn_off()) L.th_rounding = offsetof(engine_thread_state, rounding), L.th_fpcr = offsetof(engine_thread_state, fpcr);
#endif
    L.irq_pending = at(&c.irq_pending), L.irq_priority = at(&c.irq_priority), L.irq_counts = at(&c.irq_counts), L.dec_pending = at(&c.dec_pending);
    L.contexts_moved = &host_mmu::contexts_moved_step(), L.context_clock = &host_mmu::context_use_clock();
    L.go_mode = engine::go_mode_p();
    static_assert(sizeof(bool) == 1 && offsetof(run_state, fold_pc) == offsetof(run_state, fold) + 1 && offsetof(jit::mode_entry, fold_pc) == offsetof(jit::mode_entry, fold) + 1);
    if (engine::in_place() && L.guards && !L.census && L.srr0 && L.srr1 && L.hsrr0 && L.hsrr1 && L.vscr && L.hrmor_staged != ~0u && !c.hv_trace &&
        !tlb_census_on.load(std::memory_order_relaxed) && !test_env("XBOX360_EXC_LOG") &&
        !(test_env("XBOX360_JIT_MODES") && test_env("XBOX360_JIT_MODES")[0] == '0'))
        L.modes = at(&c.modes);
    L.exit_ee = static_cast<u8>(exit_kind::ee), L.exit_interp = static_cast<u8>(exit_kind::interp);
    L.exit_event = static_cast<u8>(exit_kind::yield);
    L.exit_mode = static_cast<u8>(exit_kind::mode);
    L.io_access = reinterpret_cast<void *>(&jit_io_access);
    L.io_access_on = reinterpret_cast<void *>(&jit_io_access_on);
    L.read_tb = reinterpret_cast<void *>(&jit_read_tb);
    // Every field within the unsigned-offset reach of its access, and the code pool there.
    const bool reach = L.gpr + 256 < 32768 && L.pc < 32768 && L.lr < 32768 && L.ctr < 32768 && L.crf + 8 < 4096 &&
                       L.xer < 16384 && L.rs_window < 32768 && L.rs_exit < 4096;
    L.ready = reach && jit::code_pool_ready() && jit::ret_stub() && jit::entry_stub() && jit::unwind_stub();
    if (!L.ready)
        std::fprintf(stderr, "[ppc-jit] off: %s (gpr %u pc %u lr %u ctr %u crf %u xer %u; rs window %u exit %u)\n",
                     reach ? "no code pool from the host" : "a field out of reach", L.gpr, L.pc, L.lr, L.ctr, L.crf,
                     L.xer, L.rs_window, L.rs_exit);
    return L;
}
