std::unique_ptr<native_block> compile(const layout &L, const std::vector<u32> &words, const std::vector<bool> &io, u64 ea,
                                      u32 physical, bool sf, u32 *ends_at_op, bool free_layout) {
    trace t;
    t.segments.push_back({ea, physical, words, io});
    return compile_trace(L, t, sf, ends_at_op, free_layout);
}

// What a loop's dry pass found (compile_trace): the guest registers its code held and wrote, and
// whether it had to evict one, or never went round.
struct loop_plan {
    u32 touched{}, written{};
    bool evicted{}, closed_loop{};
};

std::unique_ptr<native_block> compile_pass(const layout &L, const trace &t, bool sf, u32 *ends_at_op, const loop_plan *keep,
                                           loop_plan *dry, bool guarded, bool free_layout);

// An instruction FP's or VMX's emitter might take (a generous reading of its name, made once by
// tools/ppc_op_ids.py: a block without one needs no guard store).
bool maybe_fp_or_vec(u32 op) {
    const op_entry *e = PPC::decode(op);
    return e && fp_or_vec_named(e->id);
}

std::atomic<u64> side_tails_compiled{0};

bool side_tail_body(u32 op) {
    const op_entry *e = PPC::decode(op);
    if (!e || fp_or_vec_named(e->id)) return false;
    if (e->id == op_id::b || e->id == op_id::bc || e->id == op_id::bclr || e->id == op_id::bcctr) return false;
    // mtlr and mflr, mtctr and mfctr (an epilogue's LR from the stack).
    if (e->id == op_id::mtspr || e->id == op_id::mfspr) {
        const u32 spr = ((op >> 16) & 0x1f) | (((op >> 11) & 0x1f) << 5);
        return spr == 8 || spr == 9;
    }
    // Integer arithmetic and logic, compares, loads and stores (keeps_cr's list).
    return keeps_cr(e->id, op);
}

std::unique_ptr<native_block> compile_trace_direct(const layout &L, const trace &t, bool sf, u32 *ends_at_op, bool free_layout);

// The tiers (X360_PPC_MIR_TIER.md). XBOX360_JIT_MIR=1: both compiled, MIR's kept where it runs at
// least as much of the trace natively as this tier's (its first cut stops before FP, VMX and device
// accesses, which this tier runs). XBOX360_JIT_MIR=only: CI + MIR alone (a port's path), this tier
// only where MIR declines the trace outright.
std::unique_ptr<native_block> compile_trace(const layout &L, const trace &t, bool sf, u32 *ends_at_op, bool free_layout) {
    const int mir = mir_tier_mode();
    // Keyed traces: the x86-64 tier's, or this file's direct one (AArch64); MIR's carries no keys.
    if (t.keyed) {
        if (x64_tier()) return compile_trace_x64(L, t, sf, ends_at_op, free_layout);
#if defined(__aarch64__)
        // (The PC's halves, the run state's fold flags and the MSR within their accesses' reach.)
        const bool reach = buffer::fits(4, L.pc) && buffer::fits(4, L.pc + 4) && L.rs_fold < 4096 && L.rs_fold_pc < 4096 && buffer::fits(8, L.msr);
        return sf && reach ? compile_trace_direct(L, t, sf, ends_at_op, free_layout) : nullptr;
#else
        return nullptr;
#endif
    }
    // x86-64: its own emitter. MIR's block where that stops before an instruction it has no form for was tried too until 2026-12-26:
    // 24 to 37 ms a compile (this one's: some 0.05) for the few dozen of a game's traces it took further, past an icbi or a tlbiel;
    // it stops before the mtspr, mtvscr and mfvscr that end nearly all of them as well. XBOX360_JIT_MIR=both: so still.
    if (mir == 2 && x64_tier()) {
        u32 x64_end = 0;
        auto nb = compile_trace_x64(L, t, sf, &x64_end, free_layout);
        static const bool both = test_env("XBOX360_JIT_MIR") && std::string_view(test_env("XBOX360_JIT_MIR")) == "both";
        if (!both || (nb && !x64_end)) {
            if (ends_at_op) *ends_at_op = x64_end;
            return nb;
        }
        u32 mir_end = 0;
        auto m = compile_trace_mir(L, t, sf, &mir_end, free_layout);
        const bool take_mir = m && (!nb || m->n > nb->n);
        if (ends_at_op) *ends_at_op = take_mir || !nb ? mir_end : x64_end;
        return take_mir ? std::move(m) : std::move(nb);
    }
    if (mir == 2)
        if (auto nb = compile_trace_mir(L, t, sf, ends_at_op, free_layout)) return nb;
    u32 direct_end = 0;
    auto nb = compile_trace_direct(L, t, sf, &direct_end, free_layout);
    if (mir == 1 && nb) {
        u32 mir_end = 0;
        if (auto m = compile_trace_mir(L, t, sf, &mir_end, free_layout); m && m->n >= nb->n) {
            if (ends_at_op) *ends_at_op = mir_end;
            return m;
        }
    }
    if (ends_at_op) *ends_at_op = direct_end;
    return nb;
}
