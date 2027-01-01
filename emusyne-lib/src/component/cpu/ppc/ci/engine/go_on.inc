// This thread's counts of what happens thousands of times a second, into the engine's.
void engine::merge_hot() {
    hot_counters &h = tls.hot;
    const std::lock_guard held(lock);
    static_assert(sizeof(hot_counters) % sizeof(u64) == 0);
    u64 *const from = reinterpret_cast<u64 *>(&h), *const to = reinterpret_cast<u64 *>(static_cast<hot_counters *>(&stats));
    for (size_t i = 0; i < sizeof(hot_counters) / sizeof(u64); ++i) to[i] += from[i], from[i] = 0;
}

bool engine::keyed_native(u64 ea) {
    static const char *const v = test_env("XBOX360_JIT_KEYED");
#if defined(__aarch64__)
    // AArch64: the direct tier's (ppc_jit.cpp), where chains go on in place (its mode changes are a64_mode_stub's).
    static const bool on = in_place() && !(v && !std::strcmp(v, "0"));
#else
    static const bool on = jit::x64_tier() && in_place() && jit::mir_tier_mode() == 2 && !(v && !std::strcmp(v, "0"));
#endif
    static const std::pair<u64, u64> range = [] {
        char *end = nullptr;
        const u64 lo = v ? std::strtoull(v, &end, 16) : 0;
        return v && *end == '-' ? std::pair<u64, u64>{lo, std::strtoull(end + 1, nullptr, 16)} : std::pair<u64, u64>{0, ~0ull};
    }();
    return on && (ea & 0xffffffffull) >= range.first && (ea & 0xffffffffull) < range.second;
}

bool engine::in_place() {
    // On everywhere (XBOX360_GO_ON=0: chains leave for the run loop). On macOS it was off from 2026-12-23 to 12-25: with it
    // Skyrim stood still at its first load in about four runs of five, and about one in eight without. The cause was not
    // this but the three cores' 100 us slice, at which the game's threads miss their rendezvous now and then either way
    // (2 of 25 runs with chains leaving); with the slice at 25 us (xbox360.cpp) it has stood still in none of 18 runs and
    // of three 29-disc sweeps with this on. The owner's yes, 2026-12-25, both together.
    static const bool on = !(test_env("XBOX360_GO_ON") && test_env("XBOX360_GO_ON")[0] == '0');
    return on;
}

// The word at `pc`, read through a data translation (which raises nothing) from RAM as it is; 0 where there is none.
u32 engine::census_word(core &c, u64 pc) const {
    u32 physical = 0;
    const u8 *ram = m.ram ? m.ram(m.opaque) : nullptr;
    return ram && m.data_page && m.data_page(m.opaque, c, pc, false, physical) ? load_be32(ram + physical) : 0;
}

void engine::step_in_place(core &c, run_state *rs) {
    engine *const e = tls.self;
    if (e->profile) c.profile_pc = static_cast<u32>(c.regs.pc);
    if (e->exit_census) [[unlikely]] note_exit(c.regs.pc, e->census_word(c, c.regs.pc));
    const u64 n = c.run(1);
    // The interpreter's FP leaves the host rounding to nearest (ppc_fpu.cpp in_mode): a chain in another FPSCR[RN] (enter set the
    // host in it) has its own put back, or native code after this in the chain rounded to nearest.
    if (tls.rounding) chain_fpcr_back();
    rs->budget -= static_cast<i64>(n);
    tls.hot.interpreted += n;
    tls.hot.chain_instructions -= n; // (the budget's part of the chain's count is the interpreter's)
    c.cycles -= n;                    // (which counted them itself)
}

void engine::note_guarded() { ++tls.hot.went_on[static_cast<u8>(exit_kind::guard)]; }
void engine::note_unit_trap() { ++tls.hot.unit_traps; }

bool engine::fill_in_place(core &c, run_state *rs) {
    engine_thread_state &t = tls;
    engine *const e = t.self;
    // XBOX360_FILL_IN_PLACE=0 (a test switch): an empty slot's block not built from inside the chain; the chain leaves for the
    // run loop, the rest of going on in place kept.
    static const bool refused = test_env("XBOX360_FILL_IN_PLACE") && test_env("XBOX360_FILL_IN_PLACE")[0] == '0';
    if (refused) return false;
    if (!e || c.stopped || c.suspended || t.kicked || (jit::word_kicks && jit::leave_waits(c)) || e->rebuild_page != ~0u || rs->budget <= 0) return false;
    const u64 at = c.regs.pc;
    u32 physical{};
    if (!e->m.code_page(e->m.opaque, c, at, physical)) {
        ++tls.hot.misses_stepped;
        step_in_place(c, rs);
        return true;
    }
    const bool sf = c.mode64();
    const u64 store_key = (static_cast<u64>(static_cast<u32>(at)) << 32) | physical | (sf ? 1ull << 31 : 0);
    const std::lock_guard held(e->lock);
    block *b;
    if (auto found = e->blocks.find(store_key); found != e->blocks.end()) b = found->second.get(), ++e->stats.misses_found;
    else b = e->build_best(c, at, physical, sf), ++e->stats.misses_built;
    return b && e->m.publish(e->m.opaque, static_cast<u32>(at), physical, e->best_p(b));
}

engine::onward engine::go_on(core &c, run_state *rs, exit_kind was) {
    engine *const e = tls.self;
    if (!e || !e->exit_census) [[likely]] return go_on_now(c, rs, was);
    e->note_place(was, c.regs.pc, c.regs.pc, true);
    const u64 from = host_ticks();
    const onward on = go_on_now(c, rs, was);
    tls.hot.go_on_ticks += host_ticks() - from;
    return on;
}

void engine::note_mode(core &c, bool fold, bool fold_pc) {
    const engine_thread_state &t = tls;
    if (!jit_layout.modes || !m.mode_facts || !guards_attached || !t_modes || !(m.keys_settled && m.keys_settled(m.opaque))) return;
    jit::mode_entry &e = t_modes->entry[c.regs.pir & 7][t.key & 31];
    if (e.key == t.key && e.moved == *static_cast<const u64 *>(jit_layout.contexts_moved) && e.fold == fold && e.window == t.window) [[likely]] return;
    e = {};
    if (!m.mode_facts(m.opaque, t.key, e)) return void(e = {});
    e.key = t.key, e.stale_at = &specs_stale, e.aperture = t.aperture, e.window = t.window, e.thread = &tls;
    for (unsigned k = 0; k < 4; ++k) e.states[k] = contexts[k];
    e.fold = fold, e.fold_pc = fold_pc, e.fold_here = fold_pc && !(c.regs.msr & MSR_IR);
}

// The notes of calls stand for a place in an aperture: good while no context has changed its key (host_mmu's step).
static void notes_with_contexts(core &c, const void *step) {
    if (!step) return;
    if (const u64 moved = __atomic_load_n(static_cast<const u64 *>(step), __ATOMIC_ACQUIRE); c.notes_moved != moved) c.forget_notes(), c.notes_moved = moved;
}

engine::onward engine::go_on_now(core &c, run_state *rs, exit_kind was) {
    engine_thread_state &t = tls;
    engine *const e = t.self;
    if (!e || !in_place() || c.stopped || c.suspended || rs->budget <= 0 || t.kicked || t.exited || (jit::word_kicks && jit::leave_waits(c)) ||
        t.epoch != e->epoch.load(std::memory_order_acquire) || e->specs_stale.load(std::memory_order_acquire) || e->rebuild_page != ~0u ||
        e->any_done.load(std::memory_order_acquire))
        return {};
    if (c.ee_check) {
        // The fixed clock's loop asks with the cycles counted; free running, asked here where one may be pending.
        if (!e->free_running) return {};
        c.ee_check = false;
        if (std::atomic_ref<u8>(c.irq_hint).load(std::memory_order_acquire) && c.mem.external_check) c.mem.external_check(c.mem.ctx, c);
        if (c.stopped) return {};
    }
    const u64 pc = c.regs.pc;
    if (pc & 3) return {};
    if (e->jit && !rn_off() && (c.regs.fpscr & 3) != t.rounding) {
        // FPSCR[RN] changed (mtfsf and its kin): the host's FPCR in the new mode here, as enter would set it for the next chain
        // (Call of Duty 2 changes it ~22,500 times a second, each one the chain's end before).
        t.rounding = c.regs.fpscr & 3;
        t.fpcr = with_guest_rounding(t.fpcr, t.rounding);
        set_host_fpcr(t.fpcr);
        ++tls.hot.rn_entries;
    }
    if (const u64 key = e->m.key(e->m.opaque, c); key != t.key) {
        t.aperture = e->m.select(e->m.opaque, key);
        t.key = key;
        ++tls.hot.contexts;
        ++tls.hot.switches_by_thread[c.regs.pir & 7];
    }
    notes_with_contexts(c, e->jit_layout.contexts_moved);
    t.window = t.aperture && e->m.window ? e->m.window(e->m.opaque) : nullptr;
    if (!t.window) {
        t.key = ~0ull; // the loop selects anew
        return {};
    }
    const bool fold = e->m.fold_keys && e->m.fold_keys(e->m.opaque, c), fold_pc = fold && (~c.regs.msr & (MSR_IR | MSR_DR));
    if ((pc >> 32) && (!fold_pc || (c.regs.msr & MSR_IR) || (pc & ~(KEY_BITS | 0x7fffffffull)))) return {};
    const unsigned k = guards_attached ? (fp_off(c) ? 1u : 0u) | (vec_off(c) ? 2u : 0u) : 0u;
    run_state *const to = contexts[k];
    if (to != rs) {
        to->budget = rs->budget, to->ram = rs->ram, to->m = rs->m;
        to->entry_sp = rs->entry_sp, to->entry_lr = rs->entry_lr;
        to->exit = exit_kind::none, to->left_op = 0;
        t.active = t.last = to;
        if (k) ++tls.hot.fp_off_entries;
        ++tls.hot.context_entries[k];
    }
    // A kick while this ran (in C, so not native code's) armed the pages of the run state active then, rs's; native code in
    // `to` stores to its own and would not see it, the thread then running on to its next timer or kick (an interrupt taken in
    // place changes the units' state, so the run state, at nearly every one). Looked at again now that a kick arms `to`'s, as
    // enter looks again once its chain is the one a kick finds.
    std::atomic_signal_fence(std::memory_order_seq_cst);
    if (t.kicked) return {};
    e->note_mode(c, fold, fold_pc);
    to->at = nullptr;
    to->aperture = t.aperture, to->window = t.window;
    set_window_base(to->window);
    to->fold = fold, to->fold_pc = fold_pc && (!k || (e->m.keys_settled && e->m.keys_settled(e->m.opaque)));
    if (e->profile) c.profile_pc = static_cast<u32>(pc);
    void *const *const p = *reinterpret_cast<void *const *const *>(t.aperture + (static_cast<u64>(static_cast<u32>(pc)) << 1));
    t.entered_code = p[-1], t.entered_pc = pc;
    ++tls.hot.went_on[static_cast<u8>(was) & 15];
    return {to, t.aperture, p};
}
