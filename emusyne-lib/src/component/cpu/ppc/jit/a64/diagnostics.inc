u64 call_site_counts[CALL_SITES];
std::atomic<u32> call_site_next{0};
// XBOX360_JIT_FCMP_CHECK=1: native fcmpu's result and operands against the registers in memory
// (after its block's registers are written back), each difference printed (the first 64).
// =2: also every FPR the cache holds clean, against memory (a stale copy is a difference): `held`
// the guest FPRs stored after the two operands, in ascending order.
void check_fcmp_cache(core &c, u32 held, u64 cia, const u64 *seen) {
    static std::atomic<u32> told{0};
    u32 i = 2;
    for (u32 r = 0; r < 32; ++r)
        if ((held >> r) & 1) {
            if (seen[i] != c.regs.fpr[r] && told.fetch_add(1) < 64)
                std::fprintf(stderr, "[jit fcache] %08llx f%u cached %016llx, memory %016llx (thread %u)\n",
                             static_cast<unsigned long long>(cia), r, static_cast<unsigned long long>(seen[i]),
                             static_cast<unsigned long long>(c.regs.fpr[r]), static_cast<unsigned>(c.regs.pir));
            ++i;
        }
}
void check_fcmp(core &c, u32 op, u64 cia, const u64 *seen) {
    const u32 fa = (op >> 16) & 31, fb = (op >> 11) & 31, field = (op >> 23) & 7;
    const u64 A = c.regs.fpr[fa], B = c.regs.fpr[fb];
    const double a = std::bit_cast<double>(A), b = std::bit_cast<double>(B);
    const u32 cc = (a != a || b != b) ? 1 : a < b ? 8 : a > b ? 4 : 2;
    static std::atomic<u32> told{0};
    if ((cc != c.regs.crf[field] || A != seen[0] || B != seen[1]) && told.fetch_add(1) < 64)
        std::fprintf(stderr, "[jit fcmp] %08llx f%u f%u cr%u: native %x from %016llx %016llx, memory %x from %016llx %016llx (thread %u)\n",
                     static_cast<unsigned long long>(cia), fa, fb, field, c.regs.crf[field], static_cast<unsigned long long>(seen[0]),
                     static_cast<unsigned long long>(seen[1]), cc, static_cast<unsigned long long>(A), static_cast<unsigned long long>(B),
                     static_cast<unsigned>(c.regs.pir));
}
