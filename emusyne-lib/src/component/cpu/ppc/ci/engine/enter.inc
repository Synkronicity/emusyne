// A chain entered from the loop, with x22 the context the core's state wants: the FP-off one where
// FP's fast path is not allowed, the home one otherwise. Whatever the chain changed in the run
// state comes back to the home one.
void engine::enter(core &c, run_state &home, handler h, const cell *cells) {
    run_state *er = &home;
    const unsigned k = guards_attached ? (fp_off(c) ? 1u : 0u) | (vec_off(c) ? 2u : 0u) : 0u;
    if (k) {
        er = contexts[k];
        er->budget = home.budget, er->aperture = home.aperture, er->window = home.window, er->ram = home.ram;
        er->m = home.m, er->exit = exit_kind::none, er->at = nullptr;
        // Data keys folded as the loop found them. Left behind (to 2026-12-12), the hypervisor, which
        // runs with FP and VEC off and so always here, never folded a keyed data address: every one
        // took the slow path, its page-zeroing loop's dcbzl (0x3D0) among them, ~170,000 a second in
        // Mirror's Edge, where the game maps and unmaps its pages that often. PCs not: folding them
        // in these chains hung the boot at POST 69 (or 61), 2026-12-11.
        er->fold = home.fold;
        er->fold_pc = home.fold_pc && m.keys_settled && m.keys_settled(m.opaque);
        ++tls.hot.fp_off_entries;
        ++tls.hot.context_entries[k];
    }
    tls.active = tls.last = er;
    tls.jump = &er->jump;
    tls.running = &c;
    if (!t_modes) t_modes = std::make_unique<mode_table>();
    c.modes = t_modes->entry[c.regs.pir & 7];
    // FPSCR[RN] other than nearest: the chain runs the host in that mode (native FP follows it;
    // VMX's arithmetic and the devices' code set nearest around themselves).
    const u32 rn = jit && !rn_off() ? c.regs.fpscr & 3 : 0;
    tls.rounding = rn;
    // (The x86-64 tier's VMX runs in an MXCSR of its own, which a fault or a loop's guard leaves from: put back here.)
    const bool keeps = rn || (jit && jit::x64_tier());
    const u64 fpcr = host_fpcr();
    if (rn) set_host_fpcr(with_guest_rounding(fpcr, rn)), ++tls.hot.rn_entries;
    tls.fpcr = rn ? with_guest_rounding(fpcr, rn) : fpcr;
    tls.in_chain = true;
    // A kick between the loop's look at the flag and here: it found no chain (nothing armed), so the
    // chain is not entered (free running's native code would not see it).
    std::atomic_signal_fence(std::memory_order_seq_cst);
    set_window_base(er->window);
    if (!tls.kicked) {
        if (!PPC_CI_SETJMP(er->jump)) {
#if defined(__aarch64__) || defined(__x86_64__)
            // Through the entry stub where there is one: sp and x30 (x86-64: rsp, rbp) kept for a guard's resumption.
            static const entry_fn through = reinterpret_cast<entry_fn>(jit::entry_stub());
            if (through) through(PPC_CI_ORDER(&c, cells, er, er->aperture), h);
            else
#endif
                h(PPC_CI_ORDER(&c, cells, er, er->aperture));
        }
    }
    std::atomic_signal_fence(std::memory_order_seq_cst);
    tls.in_chain = false;
    // (A chain that changed FPSCR[RN] on its way changed the host's with it: the mode stub, go_on.)
    if (keeps || tls.rounding) set_host_fpcr(fpcr);
    // The run states it was in besides the one it ended in (go_on): what native code counted there.
    const u32 thread_index = static_cast<u32>(c.regs.pir) & 7;
    const auto counted = [&](run_state *r) {
        tls.hot.native_run += r->native, r->native = 0;
        for (u32 k = 0; k < 4; ++k) tls.hot.native_calls[k] += r->calls[k], tls.hot.calls_by_thread[thread_index][k] += r->calls[k], r->calls[k] = 0;
        if (r->count) {
            const u64 ran = static_cast<u64>(-r->count);
            r->count = 0, c.cycles += ran;
            if (jit::block_count) c.native_count += ran;
        }
    };
    if (tls.last != er) {
        for (unsigned i = 0; i < EXIT_CONTEXT; ++i)
            if (contexts[i] && contexts[i] != tls.last) counted(contexts[i]);
        er = tls.last;
    }
    tls.hot.native_run += er->native;
    er->native = 0;
    for (u32 k = 0; k < 4; ++k)
        tls.hot.native_calls[k] += er->calls[k], tls.hot.calls_by_thread[thread_index][k] += er->calls[k], er->calls[k] = 0;
    // The chain was moved to the exit context (a kick, called_out): how it ended, and what native code counted there. (A block that got
    // hot as it left says so there: unseen, it stayed in the CI for another 65536 entries.)
    if (tls.exited) {
        tls.exited = false;
        er->exit = contexts[EXIT_CONTEXT]->exit;
        tls.hot.native_run += contexts[EXIT_CONTEXT]->native;
        contexts[EXIT_CONTEXT]->native = 0;
        for (u32 k = 0; k < 4; ++k)
            tls.hot.native_calls[k] += contexts[EXIT_CONTEXT]->calls[k], tls.hot.calls_by_thread[thread_index][k] += contexts[EXIT_CONTEXT]->calls[k],
                contexts[EXIT_CONTEXT]->calls[k] = 0;
    }
    // Free running's count (native code's instructions, devices' accesses), wherever native code
    // added it (the chain's context, the exit context after a kick): into the thread's tally.
    for (run_state *r : {er, contexts[EXIT_CONTEXT]})
        if (r && r->count) {
            const u64 ran = static_cast<u64>(-r->count);
            r->count = 0, c.cycles += ran;
            if (jit::block_count) c.native_count += ran;
        }
    if (er != &home) home.budget = er->budget, home.exit = er->exit, home.at = er->at, home.left_op = er->left_op, er->left_op = 0;
    // The mode it ended in (go_on), for what the loop still does with this chain's end (run_ci_once).
    home.aperture = er->aperture, home.window = er->window, home.fold = er->fold;
    home.fold_pc = er->fold && (~c.regs.msr & (MSR_IR | MSR_DR));
    tls.active = &home;
}
