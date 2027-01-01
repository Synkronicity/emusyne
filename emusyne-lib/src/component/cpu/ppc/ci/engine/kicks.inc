// The chain's run state copied to the exit context, for its native code to go on in: every guard there leaves for the loop. What was
// counted so far stays the first one's (enter adds up both).
static run_state *to_exit_context(engine_thread_state &t) {
    run_state *const exit_context = contexts[EXIT_CONTEXT];
    std::memcpy(static_cast<void *>(exit_context), t.active, sizeof(run_state));
    exit_context->count = 0, exit_context->native = 0;
    for (auto &calls : exit_context->calls) calls = 0;
    t.exited = true;
    return exit_context;
}

u64 engine::kick_budget(u64 live, bool native, u64 x22) {
    engine_thread_state &t = tls;
    t.kicked = true;
    if (t.self) ++t.self->stats.kicks_called;
    if (!t.active || !t.in_chain) return 0;
    run_state *const exit_context = contexts[EXIT_CONTEXT];
    // Already on its way out through the exit context: nothing more.
    if (t.free && native && x22 == reinterpret_cast<u64>(exit_context)) return 0;
    // The budget live where the vCPU stopped: native code's x15 (the exact layout's), or the run
    // state's (the CI's cells charge it in either).
    i64 left = native && !t.free ? static_cast<i64>(live) : t.active->budget;
    if (left > t.active->budget + (i64{1} << 32)) left = t.active->budget; // not a budget: the run state's
    if (left > 0) t.forfeit += left;
    t.active->budget = 0;
    if (!t.free) return 0;
    if (jit::word_kicks) return jit::ask_leave(*t.running), 0;
    // Free running: native code charges nothing. Stopped in native code with x22 the chain's
    // context: x22 to the exit context (the run state copied there), so its next guard store (a
    // block's entry or a back edge) leaves for the loop. Anywhere else in the chain (a cell, a
    // helper native code called, whose x22 may be its own): the chain's context's pages armed.
    if (native && x22 == reinterpret_cast<u64>(t.active) && guards_attached) {
        ++t.self->stats.exit_context_kicks;
        return reinterpret_cast<u64>(to_exit_context(t)) | 1;
    }
    t.armed = true;
    return reinterpret_cast<u64>(t.active);
}

void engine::leave_soon() {
    engine_thread_state &t = tls;
    t.kicked = true;
    ++stats.leave_soon_called;
    if (!t.active || !t.in_chain) return;
    if (t.active->budget > 0) t.forfeit += t.active->budget;
    t.active->budget = 0;
    if (t.free && jit::word_kicks) return jit::ask_leave(*t.running);
    if (!t.free || !g_jit_guards.protect) return;
    if (t.handing) return void(t.asked = true);
    for (unsigned i = 0; i < g_jit_guards.event_count; ++i) g_jit_guards.protect(g_jit_guards.event_first + i);
    t.armed = true;
}

// Around a call from native code that takes the run state to go on in from its result (the direct tier's). leave_soon was asked for
// in there a million times in three minutes of Red Dead's town, each by five guard pages protected and freed again, in the page tables
// with their TLB invalidations: 0.05 of a host core. Now the thread is given the exit context instead. XBOX360_JIT_LEAVE_PAGES=1 (a
// test's): by the pages, as before.
static void call_out() {
    static const bool pages = test_env("XBOX360_JIT_LEAVE_PAGES") != nullptr;
    engine_thread_state &t = engine::thread_state();
    t.handing = !pages && t.free && t.in_chain, t.asked = false;
}
static u64 called_out(void *state, bool done) {
    engine_thread_state &t = engine::thread_state();
    t.handing = false;
    if (!done) return 0; // (native code leaves for the loop by itself)
    if (!std::exchange(t.asked, false) || state == contexts[EXIT_CONTEXT]) return 1;
    if (state == t.active && guards_attached) {
        ++t.self->stats.handed_exits;
        return reinterpret_cast<u64>(to_exit_context(t));
    }
    t.self->leave_soon(); // (another state than the chain's: by the pages)
    return 1;
}

// The pages a kick armed (free running) writable again, the chain out.
void disarm() {
    engine_thread_state &t = engine::thread_state();
    if (!t.armed || !g_jit_guards.unprotect) return;
    t.armed = false;
    for (unsigned i = 0; i < g_jit_guards.event_count; ++i) g_jit_guards.unprotect(g_jit_guards.event_first + i);
}

void engine::describe(u64 pc) {
    engine_thread_state &t = tls;
    std::fprintf(stderr, "[stall]   thread state: in chain %d, kicked %d, armed %d, free %d, active %p\n", t.in_chain, t.kicked, t.armed,
                 t.free, static_cast<void *>(t.active));
    engine *const e = t.self;
    if (!e) return;
    const std::lock_guard held(e->lock);
    if (auto found = e->by_code.upper_bound(static_cast<uintptr_t>(pc)); found != e->by_code.begin()) {
        const jit::native_block *nb = std::prev(found)->second;
        if (pc >= reinterpret_cast<uintptr_t>(nb->code) && pc < reinterpret_cast<uintptr_t>(nb->code) + nb->code_bytes)
            std::fprintf(stderr, "[stall]   native block %#llx (%u instructions, %zu segments), +%llu of %u bytes, page G%u, free layout %d\n",
                         static_cast<unsigned long long>(nb->ea), nb->n, nb->segments.size(),
                         static_cast<unsigned long long>(pc - reinterpret_cast<uintptr_t>(nb->code)), nb->code_bytes, nb->page, nb->free_layout);
    }
}
