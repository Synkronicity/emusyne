// The FPRs and VRs a native site held dirty in NEON registers, written from the fault context's
// SIMD registers (its 32 low halves, then its 32 high halves: host_memory::aarch64_fault_context)
// into the register file, as the JIT's str d / str q would have: native code stores none of them
// before an access (the owner, 2026-12-08: no stores before accesses; the fault handler restores).
static void restore_vectors(core &c, const jit::site &at, const u64 *simd, const u64 *gprs) {
    // Those in the native frame (spilled there).
    for (const jit::site::slot &slot : at.vslots) {
        const u8 *from = reinterpret_cast<const u8 *>(gprs[slot.base]) + slot.disp;
        if (slot.key >= 128) std::memcpy(&c.regs.fpr[slot.key - 128], from, 8);
        else std::memcpy(&c.regs.vr[slot.key], from, 16);
    }
    if (!at.vcount) return;
    if (!simd) {
        std::fprintf(stderr, "[ppc-jit] a native fault with %u vector registers dirty and no SIMD state saved\n", at.vcount);
        std::abort();
    }
    // AArch64: the low halves (v0-v31), then the high ones; x86-64: FXSAVE's XMM area, each register's two halves
    // together.
#if defined(__x86_64__)
    const auto low = [&](u32 h) { return &simd[2 * h]; };
    const auto high = [&](u32 h) { return &simd[2 * h + 1]; };
#else
    const auto low = [&](u32 h) { return &simd[h]; };
    const auto high = [&](u32 h) { return &simd[32 + h]; };
#endif
    for (u32 i = 0; i < at.vcount; ++i) {
        const u32 k = at.vkey[i], h = at.vhost[i];
        if (k >= 128) std::memcpy(&c.regs.fpr[k - 128], low(h), 8);
        else {
            u8 *const v = reinterpret_cast<u8 *>(&c.regs.vr[k]);
            std::memcpy(v, low(h), 8);
            std::memcpy(v + 8, high(h), 8);
        }
    }
}

// A native site's dirty guest state into the register file, from the fault context (its GPRs, the
// site's constants and compares, its SIMD registers): GPRs, LR, CTR, all of XER, then XER[CA], then
// the CR fields (their SO is XER's there), then the FPRs and VRs (jit::site's keys).
void restore_site(core &c, const jit::site &at, const u64 *gprs, const u64 *simd) {
    using S = jit::site;
    for (u32 r = 0; r < 32; ++r)
        if (at.dirty >> r & 1) c.regs.gpr[r] = jit::site_value(at, r, gprs);
    if (at.dirty >> S::KEY_LR & 1) c.regs.lr = jit::site_value(at, S::KEY_LR, gprs);
    if (at.dirty >> S::KEY_CTR & 1) c.regs.ctr = jit::site_value(at, S::KEY_CTR, gprs);
    if (at.dirty >> S::KEY_XER & 1) c.regs.xer = static_cast<u32>(jit::site_value(at, S::KEY_XER, gprs));
    if (at.dirty >> S::KEY_CA & 1)
        c.regs.xer = (c.regs.xer & ~(1u << 29)) | static_cast<u32>(jit::site_value(at, S::KEY_CA, gprs) & 1) << 29;
    for (u32 f = 0; f < 8; ++f)
        if (at.dirty >> (S::KEY_CR + f) & 1) c.regs.crf[f] = jit::site_cr(at, f, gprs, c.regs.xer);
    // The lazy fcmps (their operands as they are, before restore_vectors writes the register file).
    for (const S::fp_compare &f : at.fp_compares) {
        const auto value = [&](u8 place, u8 base, i32 disp) {
            double v;
            std::memcpy(&v, place == S::HOME ? reinterpret_cast<const u8 *>(gprs[base]) + disp : reinterpret_cast<const u8 *>(&simd[2 * place]), 8);
            return v;
        };
        const double a = value(f.a, f.base_a, f.disp_a), b = value(f.b, f.base_b, f.disp_b);
        const u8 bits = a < b ? 8 : a > b ? 4 : a == b ? 2 : 1;
        if (f.field < 8) c.regs.crf[f.field] = bits;
        else c.regs.fpscr = (c.regs.fpscr & ~0xf000u) | static_cast<u32>(bits) << 12;
    }
    restore_vectors(c, at, simd, gprs);
}

// The native code of a block gone that holds `pc`.
static jit::native_block *holding(const block &b, u64 pc) {
    for (jit::native_block *const n : {b.native.get(), b.led.get()})
        if (n && pc >= reinterpret_cast<uintptr_t>(n->code) && pc < reinterpret_cast<uintptr_t>(n->code) + n->code_bytes) return n;
    return nullptr;
}

void engine::back_edge_event(const u64 *gprs, const u64 *simd, u64 pc) {
    const std::lock_guard held(lock);
    jit::native_block *nb = nullptr;
    if (auto found = by_code.upper_bound(static_cast<uintptr_t>(pc)); found != by_code.begin()) {
        jit::native_block *candidate = std::prev(found)->second;
        if (pc >= reinterpret_cast<uintptr_t>(candidate->code) && pc < reinterpret_cast<uintptr_t>(candidate->code) + candidate->code_bytes)
            nb = candidate;
    }
    for (size_t g = graveyard.size(); !nb && g-- > 0;) nb = holding(*graveyard[g], pc);
    const jit::site *at = nb ? jit::site_at(*nb, pc) : nullptr;
    if (!at) {
        std::fprintf(stderr, "[ppc-jit] a back edge's guard at %#llx has no site\n", static_cast<unsigned long long>(pc));
        std::abort();
    }
    core &c = *reinterpret_cast<core *>(gprs[HOST_CPU_REG] - HOST_CPU_PAST);
    restore_site(c, *at, gprs, simd);
    // The loop's count so far (a direct block's; the round it leaves at was not yet counted).
    if (jit::cycle_tally && !nb->mir) reinterpret_cast<run_state *>(gprs[HOST_RS_REG])->count += static_cast<i64>(gprs[HOST_BUDGET_REG]);
    c.regs.pc = (nb->keyed ? key_of(&c) : 0) | (nb->region ? nb->segments[at->segment].ea : nb->ea);
    ++stats.back_edge_events;
}

void engine::unit_guard(const u64 *gprs, const u64 *simd, u64 pc) {
    // Each thread's last guards by their pc, looked up without the engine's lock (a guest thread's first FP or VMX instruction
    // after each switch: some thousand a second on each thread, at a few hundred places). A block's code goes only with its
    // native_block, and natives_gone moves before any does; this thread is in the block it asks for, which cannot go meanwhile.
    struct known {
        u64 pc{}, gone{};
        const engine *of{};
        jit::native_block *nb{};
        const jit::site *at{};
    };
    static thread_local std::array<known, 256> guards{};
    const u64 gone = natives_gone.load(std::memory_order_acquire);
    known &k = guards[(pc ^ pc >> 9) & (guards.size() - 1)];
    jit::native_block *nb = nullptr;
    const jit::site *at = nullptr;
    if (k.pc == pc && k.gone == gone && k.of == this) nb = k.nb, at = k.at;
    else {
        const std::lock_guard held(lock);
        const auto holds = [&](const jit::native_block *b) {
            return b && pc >= reinterpret_cast<uintptr_t>(b->code) && pc < reinterpret_cast<uintptr_t>(b->code) + b->code_bytes;
        };
        if (auto found = by_code.upper_bound(static_cast<uintptr_t>(pc)); found != by_code.begin() && holds(std::prev(found)->second))
            nb = std::prev(found)->second;
        for (size_t g = graveyard.size(); !nb && g-- > 0;)
            nb = holding(*graveyard[g], pc);
        at = nb ? jit::site_at(*nb, pc) : nullptr;
        k = {pc, gone, this, nb, at};
    }
    if (!at) {
        std::fprintf(stderr, "[ppc-jit] a unit's guard at %#llx has no site\n", static_cast<unsigned long long>(pc));
        std::abort();
    }
    core &c = *reinterpret_cast<core *>(gprs[HOST_CPU_REG] - HOST_CPU_PAST);
    auto *const rs = reinterpret_cast<run_state *>(gprs[HOST_RS_REG]);
    restore_site(c, *at, gprs, simd);
    const jit::native_block::segment sg =
        at->segment < nb->segments.size() ? nb->segments[at->segment] : jit::native_block::segment{nb->ea, nb->physical, nb->n};
    c.regs.pc = nb->sf ? (nb->keyed ? key_of(&c) : 0) | (sg.ea + 4ull * at->instruction) : zext32(sg.ea + 4ull * at->instruction);
    if (!nb->free_layout) rs->budget += static_cast<i64>(sg.n - at->instruction); // (on_guard stored the register's)
    else if (nb->mir ? jit::block_count : jit::cycle_tally) rs->count += static_cast<i64>(sg.n - at->instruction);
}
