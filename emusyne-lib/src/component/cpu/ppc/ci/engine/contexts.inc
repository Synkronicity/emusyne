// Each context's slots armed for good (bit g: slot Gg): 0 (home) none; 1, FP off: G1 and G3; 2, VEC
// off: G2 and G3; 3, both: G1, G2, G3; 4, the exit context, all four. Free running, a kick that
// finds the vCPU in native code switches x22 to the exit context (a copy of the chain's run state):
// its next guard store, whatever the block's class, leaves for the loop, and no page is edited.
constexpr unsigned EXIT_CONTEXT = 4;
static_assert(offsetof(run_state, entry_sp) == jit::RS_ENTRY_SP && offsetof(run_state, entry_lr) == jit::RS_ENTRY_LR,
              "the entry stub's words");
// jit::entry_stub: the handler's arguments, then the handler (x24).
typedef void (*entry_fn)(PPC_CI_ORDER(cpu_at cpu, const cell *c, run_state *rs, u8 *ap), handler h) PPC_CI_CC;
constexpr u8 ARMED[5] = {0, 0b1010, 0b1100, 0b1110, 0b1111};
thread_local run_state *contexts[5]{};
// AArch64: a unit's guard inside a block fired with that unit off (on_guard, which restored the registers there): 1 FP, 2 VMX;
// the run loop takes it (its guard case).
thread_local u8 t_unit_fired{};
// The modes of each guest thread this host thread runs, by PIR (jit::mode_entry).
struct mode_table { jit::mode_entry entry[8][32]; };
thread_local std::unique_ptr<mode_table> t_modes;

// A store to an armed guard page of one of the thread's contexts: a block's entry guard (nothing of
// it run) or, free running, a back edge's (8 bytes into the page: the loop at its start). A slot
// armed for good: a guard exit (FP's or VMX's fast path not allowed); one a kick armed: an event.
// The run state leaves at a `ret` (x30 is still the loop's), the exact layout's budget from x15.
// Native code's pinned registers in a fault context's GPRs (ppc_mir.cpp's pins): AArch64 x20 the CPU,
// x22 the run state, x15 the budget; x86-64 r12, r14 and rbx (encoding order, MIR's hard registers).
#if defined(__x86_64__)
constexpr unsigned HOST_CPU_REG = 13, HOST_RS_REG = 14, HOST_BUDGET_REG = 3;
constexpr u64 HOST_CPU_PAST = CPU_BIAS;
#else
constexpr unsigned HOST_CPU_REG = 20, HOST_RS_REG = 22, HOST_BUDGET_REG = 15;
constexpr u64 HOST_CPU_PAST = 0;
#endif

bool on_guard(void *, u64 address, host_memory::host_fault_context &context) {
    auto *rs = reinterpret_cast<run_state *>(context.gpr[HOST_RS_REG]);
    const u64 base = reinterpret_cast<u64>(rs);
    // Asked to leave by its core's word (jit::word_kicks): the slot's second run.
    const bool asked = jit::word_kicks && address - (base + jit::LEAVE_SHIFT) < 5 * 4096;
    const u64 at = asked ? address - jit::LEAVE_SHIFT : address;
    if (at < base + 4096 || at >= base + 5 * 4096) return false;
    const unsigned g = static_cast<unsigned>((at - base) / 4096 - 1);
    unsigned k = 0;
    while (k < EXIT_CONTEXT && contexts[k] != rs) ++k;
    rs->exit = !asked && k < EXIT_CONTEXT && (ARMED[k] >> g & 1) ? exit_kind::guard : exit_kind::event;
    const engine_thread_state &t = engine::thread_state();
#if defined(__aarch64__)
    // A unit's guard before its first instruction in the block (UNIT_GUARD, MOVE_GUARD): the registers restored at that
    // instruction and the budget given back for the rest (engine::unit_guard), then out to the run loop, which raises the
    // unit's unavailable interrupt there (or, a kick's, takes the kick there). VMX's loads, stores and moves go on where
    // MSR[VEC] is set (VSCR[NJ] armed the page): the store passed over.
    if (const u64 off = address & 4095; (off == jit::UNIT_GUARD || off == jit::MOVE_GUARD) && t.self) {
        const core &cpu = *reinterpret_cast<const core *>(context.gpr[HOST_CPU_REG] - HOST_CPU_PAST);
        if (rs->exit == exit_kind::guard && off == jit::MOVE_GUARD && (cpu.regs.msr & MSR_VEC)) {
            rs->exit = exit_kind::none;
            context.pc += 4;
            return true;
        }
        if (!t.free) rs->budget = static_cast<i64>(context.gpr[HOST_BUDGET_REG]);
        t.self->unit_guard(context.gpr.data(), context.simd_low.data(), context.pc);
        // Where chains go on in place: the unit's unavailable interrupt by the CI's handler on the chain's own stack
        // (h_unit_off, as x86-64's: sp and x30 the chain's, as the unwind stub puts them back), which goes on at the
        // interrupt's vector. With the unit on (FPSCR[NI], VSCR[NJ]) or the budget spent it leaves, and the loop's guard
        // case runs the instruction.
        if (rs->exit == exit_kind::guard && engine::in_place()) {
            rs->exit = exit_kind::none;
            context.sp = rs->entry_sp, context.gpr[30] = rs->entry_lr;
            context.pc = g == jit::G_FP ? reinterpret_cast<u64>(&h_unit_off<MSR_FP, VEC_FP_UNAVAILABLE>)
                                        : reinterpret_cast<u64>(&h_unit_off<MSR_VEC, VEC_VMX_UNAVAILABLE>);
            return true;
        }
        if (rs->exit == exit_kind::guard) t_unit_fired = g == jit::G_FP ? 1 : 2;
        context.pc = reinterpret_cast<u64>(jit::unwind_stub());
        return true;
    }
#endif
    if (!t.free) rs->budget = static_cast<i64>(context.gpr[HOST_BUDGET_REG]);
#if defined(__x86_64__)
    // A block's entry: the PC its address, from the header before its code, where a link that wrote none came in (the x86-64
    // tier's dispatch). A keyed block's has its low word already, and its key stays.
    if (!(address & 4095)) {
        const u64 code = context.pc - jit::mir_prologue_guard_offset(t.free);
        const u64 ea = *reinterpret_cast<const u64 *>(code - jit::BEFORE_CODE);
        u64 &pc = reinterpret_cast<core *>(context.gpr[HOST_CPU_REG] - HOST_CPU_PAST)->regs.pc;
        if (static_cast<u32>(pc) != static_cast<u32>(ea)) pc = ea;
    }
    // On in place by a handler of the CI's, on the chain's own stack: a MIR block has a frame of its own under it here, which its
    // way out would have dropped. (Left, to 2026-12-22: C ran on it, off its alignment, and a function that saves an XMM register
    // faulted: Red Dead Redemption's boot, once.)
    const auto go_in_chain = [&](auto handler) {
        rs->exit = exit_kind::none;
        context.gpr[host_memory::rsp] = rs->entry_sp, context.gpr[host_memory::rbp] = rs->entry_lr;
        context.pc = reinterpret_cast<u64>(handler);
    };
    if (rs->exit == exit_kind::guard && (address & 4095) == jit::MOVE_GUARD &&
        (reinterpret_cast<const core *>(context.gpr[HOST_CPU_REG] - HOST_CPU_PAST)->regs.msr & MSR_VEC)) {
        rs->exit = exit_kind::none;
        context.pc += jit::UNIT_GUARD_BYTES;
        return true;
    }
    if (rs->exit == exit_kind::guard && ((address & 4095) == jit::UNIT_GUARD || (address & 4095) == jit::MOVE_GUARD) && t.self) {
        t.self->unit_guard(context.gpr.data(), reinterpret_cast<const u64 *>(context.fxsave.data() + 160), context.pc);
        go_in_chain(g == jit::G_FP ? &h_unit_off<MSR_FP, VEC_FP_UNAVAILABLE> : &h_unit_off<MSR_VEC, VEC_VMX_UNAVAILABLE>);
        return true;
    }
    // An entry's guard with FP or VEC off: on in place, by the CI's cells (the chain's stack as at every block's entry).
    if (rs->exit == exit_kind::guard && t.free && (address & 4095) != 8 && engine::in_place()) {
        go_in_chain(&h_guarded);
        return true;
    }
#endif
    // Free running, a direct block's entry guard (the count's reset, movz x15, #0, just before it:
    // x15 is 0 or a link's live count) adds x15 to the count; a MIR block's leaves it alone (its
    // x15 is not a count). A back edge's (offset 8) does in back_edge_event.
    else if (jit::cycle_tally && (address & 4095) != 8 && *reinterpret_cast<const u32 *>(context.pc - 4) == 0xD280000Fu)
        rs->count += static_cast<i64>(context.gpr[HOST_BUDGET_REG]);
#if defined(__aarch64__)
    else if ((address & 4095) == 8 && t.self) t.self->back_edge_event(context.gpr.data(), context.simd_low.data(), context.pc);
#else
    // x86-64: the XMM registers as FXSAVE keeps them (from byte 160).
    else if ((address & 4095) == 8 && t.self)
        t.self->back_edge_event(context.gpr.data(), reinterpret_cast<const u64 *>(context.fxsave.data() + 160), context.pc);
#endif
#if defined(__x86_64__)
    if (asked && rs->exit == exit_kind::event && t.free && engine::in_place()) {
        go_in_chain(&h_asked);
        return true;
    }
#endif
    context.pc = reinterpret_cast<u64>(jit::unwind_stub());
    return true;
}

run_state *new_context();
void new_contexts() {
    // (word_kicks: the five in one block, their guard slots' second run after them, as large.)
    constexpr size_t bytes = 5 * 4096;
    u8 *all = nullptr;
    if (jit::word_kicks) {
        all = static_cast<u8 *>(::operator new(10 * bytes, std::align_val_t{4096}));
        std::memset(all, 0, 10 * bytes);
    }
    for (unsigned k = 0; k <= EXIT_CONTEXT; ++k) contexts[k] = all ? new (all + k * bytes) run_state{} : new_context(), contexts[k]->thread = &engine::thread_state();
}
static_assert(jit::LEAVE_SHIFT == 5 * 5 * 4096);

run_state *new_context() {
#if defined(_WIN32)
    // Windows' C runtime has no aligned_alloc, and its _aligned_malloc takes the process heap, which WHP's VM does not
    // map: aligned new, which the WHP runtime gives from its arena.
    void *page = ::operator new(5 * 4096, std::align_val_t{4096});
#else
    void *page = std::aligned_alloc(4096, 5 * 4096);
#endif
    std::memset(page, 0, 5 * 4096);
    return new (page) run_state{};
}

// Each host thread's run-state contexts, page-aligned, each with its four guard slots after it
// (X360_PPC_JIT_DESIGN.md section 3): native code's one guard store is `str xzr, [x22, #4096 * k]`.
// The slots ARMED marks (eleven) are guard pages of the thread's vCPU, write-protected once and
// never again: a chain is entered with x22 the context the core's state wants, so protection never
// changes as the threads a host thread runs change (the reference mode runs all six on one).
// The guard pages are attached to the VM of the engine they were attached for (guards_for, its
// serial): a thread's first run of another engine (a new machine, a new VM) attaches them again.
thread_local u64 guards_for{};
run_state &context_run_state(u64 serial) {
    if (!contexts[0]) new_contexts();
    if (guards_for != serial) {
        guards_for = serial;
        guards_attached = false;
        if (g_jit_guards.attach && g_jit_guards.protect) {
            void *pages[24];
            unsigned count = 0;
            for (unsigned k = 1; k < (jit::word_kicks ? EXIT_CONTEXT : EXIT_CONTEXT + 1); ++k)
                for (unsigned g = 0; g < 4; ++g)
                    if (ARMED[k] >> g & 1) pages[count++] = reinterpret_cast<u8 *>(contexts[k]) + 4096 * (1 + g);
            // word_kicks: the second run's, sixteen (no exit context, and none armed later).
            if (jit::word_kicks)
                for (unsigned k = 0; k < EXIT_CONTEXT; ++k)
                    for (unsigned g = 0; g < 4; ++g) pages[count++] = reinterpret_cast<u8 *>(contexts[k]) + jit::LEAVE_SHIFT + 4096 * (1 + g);
            const unsigned armed_count = count;
            // Every other slot after them (nine): writable until a kick arms its context's (free
            // running: time to exit, where the vCPU stopped outside native code).
            for (unsigned k = 0; k < EXIT_CONTEXT && !jit::word_kicks; ++k)
                for (unsigned g = 0; g < 4; ++g)
                    if (!(ARMED[k] >> g & 1)) pages[count++] = reinterpret_cast<u8 *>(contexts[k]) + 4096 * (1 + g);
            guards_attached = g_jit_guards.attach(pages, count, &on_guard, nullptr);
            for (unsigned i = 0; guards_attached && i < armed_count; ++i) guards_attached = g_jit_guards.protect(i);
            if (guards_attached) g_jit_guards.event_first = armed_count, g_jit_guards.event_count = count - armed_count;
            if (!guards_attached) std::fprintf(stderr, "[ppc-jit] this thread's guard pages could not be set\n");
        }
    }
    return *contexts[0];
}
