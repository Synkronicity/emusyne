// The threads take turns, SLICE instructions each, in a fixed order, so every run is the same. The
// hardware runs them side by side, so a round of slices is SLICE cycles of machine time for all of
// them: the time base and decrementers advance once per round.
static constexpr u64 SLICE = 1024;

static u64 state_hash(const PPC::core &c) {
    u64 h = 0xcbf29ce484222325ull;
    auto mix = [&](u64 v) { h = (h ^ v) * 0x100000001b3ull; };
    for (u64 v : c.regs.gpr) mix(v);
    for (u64 v : c.regs.fpr) mix(v);
    mix(c.regs.pc), mix(c.regs.lr), mix(c.regs.ctr), mix(c.regs.msr), mix(c.regs.cr_value());
    mix(c.regs.xer), mix(c.regs.dec), mix(c.regs.srr0), mix(c.regs.srr1), mix(c.dec_pending);
    return h;
}
// The vector registers and the floating-point status, apart (a NaN's bits may differ between the tiers).
static u64 vector_hash(const PPC::core &c) {
    u64 h = 0xcbf29ce484222325ull;
    auto mix = [&](u64 v) { h = (h ^ v) * 0x100000001b3ull; };
    for (const auto &v : c.regs.vr)
        for (u32 w : v.w) mix(w);
    mix(c.regs.fpscr), mix(c.regs.vscr);
    return h;
}
// Memory's, a megabyte at a time: four lanes of 8 bytes, so that 512 MB takes a moment.
static u32 memory_hash(const u8 *p, size_t bytes) {
    u64 h[4] = {1, 2, 3, 4};
    for (size_t at = 0; at + 32 <= bytes; at += 32)
        for (u32 k = 0; k < 4; ++k) {
            u64 v;
            std::memcpy(&v, p + at + 8 * k, 8);
            h[k] = (h[k] ^ v) * 0x9e3779b97f4a7c15ull;
            h[k] ^= h[k] >> 32;
        }
    const u64 all = ((h[0] * 31 + h[1]) * 31 + h[2]) * 31 + h[3];
    return static_cast<u32>(all ^ (all >> 32));
}

void core::log_state(const PPC::core &c, const char *what) const {
    std::fprintf(stderr, "[xbox360 state] %s %llu t%u pc %016llx msr %016llx lr %016llx dec %08x%s %016llx i%llu\n", what,
                 static_cast<unsigned long long>(machine_cycles), c.regs.pir, static_cast<unsigned long long>(c.regs.pc),
                 static_cast<unsigned long long>(c.regs.msr), static_cast<unsigned long long>(c.regs.lr), c.regs.dec,
                 c.dec_pending ? "*" : "", static_cast<unsigned long long>(state_hash(c)),
                 static_cast<unsigned long long>(c.cycles));
    // XBOX360_SLICE_REGS=1: each logged state's registers too, to find which one two runs differ in.
    static const bool regs = test_env("XBOX360_SLICE_REGS") != nullptr;
    if (!regs) return;
    std::fprintf(stderr, "[xbox360 regs] t%u cr %08x xer %08llx ctr %016llx srr0 %016llx srr1 %016llx", c.regs.pir,
                 static_cast<u32>(c.regs.cr_value()), static_cast<unsigned long long>(c.regs.xer),
                 static_cast<unsigned long long>(c.regs.ctr), static_cast<unsigned long long>(c.regs.srr0),
                 static_cast<unsigned long long>(c.regs.srr1));
    for (u32 i = 0; i < 32; ++i) std::fprintf(stderr, " r%u %llx", i, static_cast<unsigned long long>(c.regs.gpr[i]));
    for (u32 i = 0; i < 32; ++i)
        if (c.regs.fpr[i]) std::fprintf(stderr, " f%u %llx", i, static_cast<unsigned long long>(c.regs.fpr[i]));
    std::fprintf(stderr, "\n");
}
