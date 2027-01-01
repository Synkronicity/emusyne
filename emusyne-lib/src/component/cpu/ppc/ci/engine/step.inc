// A block that does not fit the slice: the interpreter finishes the slice exactly. Free running,
// where counts need not be exact, the slice just ends there (the block's pc stored, nothing of it
// run): the interpreter, a tenth of the CI's speed, ran ~2M instructions a second of the idle
// loop's otherwise, whose block charges 256 times its count.
void engine::finish_slice(core &c, run_state &rs) {
    if (free_running) {
        rs.budget = 0;
        return;
    }
    // Spent past zero (a host call's cycles come off unchecked): nothing left to run. As a count it would be ~2^64.
    if (rs.budget <= 0) return;
    const u64 n = c.run(static_cast<u64>(rs.budget));
    tls.hot.interpreted += n;
    rs.budget -= static_cast<i64>(n);
}

// XBOX360_FAULT_VERIFY=1 (a test switch): a native access the guest's translation refuses leaves for the interpreter as
// before faults were taken at the site, and its run of the instruction is checked against what the site would have
// raised: a storage interrupt at that instruction, DAR the native access's address (=12: every register, against the site's
// own delivery, with XBOX360_FAULT_DIRECT=1). What differs is printed.
static bool fault_verify() {
    static const bool on = test_env("XBOX360_FAULT_VERIFY") && test_env("XBOX360_FAULT_VERIFY")[0] == '1';
    return on;
}
static thread_local struct { u64 pc; u64 ea; u32 word; bool write, armed, delivered; } fault_check{};
static thread_local regs_t fault_direct_regs{}; // what the site's delivery left (XBOX360_FAULT_VERIFY=12)
static std::atomic<u64> fault_regs_differ{};
static std::atomic<u64> fault_checks{}, fault_none{}, fault_dar{};

u64 engine::step(core &c, run_state &rs) {
    if (profile) c.profile_pc = static_cast<u32>(c.regs.pc);
    const bool checking = fault_check.armed && fault_check.pc == c.regs.pc;
    fault_check.armed = false;
    const u64 n = c.run(1);
    rs.budget -= static_cast<i64>(n);
    tls.hot.interpreted += n;
    if (checking) {
        const u64 k = fault_checks.fetch_add(1, std::memory_order_relaxed);
        const bool storage = (c.regs.pc & 0xffff) == 0x300 || (c.regs.pc & 0xffff) == 0x380;
        const bool taken = storage && c.regs.srr0 == fault_check.pc;
        if (!taken) {
            const u64 m = fault_none.fetch_add(1, std::memory_order_relaxed);
            if (m < 40 || (m & (m - 1)) == 0)
                std::fprintf(stderr, "[fault-verify] %llu: native %s of %08llx at %llx (word %08x): the interpreter took no storage "
                                     "interrupt (pc now %llx, msr %llx, %llu of %llu checked)\n",
                             static_cast<unsigned long long>(m + 1), fault_check.write ? "write" : "read",
                             static_cast<unsigned long long>(fault_check.ea), static_cast<unsigned long long>(fault_check.pc), fault_check.word,
                             static_cast<unsigned long long>(c.regs.pc), static_cast<unsigned long long>(c.regs.msr),
                             static_cast<unsigned long long>(m + 1), static_cast<unsigned long long>(k + 1));
        } else if (fault_check.delivered) {
            // Field by field against the site's delivery.
            const regs_t &d = fault_direct_regs, &r = c.regs;
            char what[512]{};
            size_t at = 0;
            const auto note = [&](const char *name, u64 a, u64 b) {
                if (a != b && at < sizeof what - 64) at += std::snprintf(what + at, sizeof what - at, " %s %llx/%llx", name, static_cast<unsigned long long>(a), static_cast<unsigned long long>(b));
            };
            note("pc", d.pc, r.pc), note("msr", d.msr, r.msr), note("srr0", d.srr0, r.srr0), note("srr1", d.srr1, r.srr1);
            note("dar", d.dar, r.dar), note("dsisr", d.dsisr, r.dsisr), note("lr", d.lr, r.lr), note("ctr", d.ctr, r.ctr);
            note("xer", d.xer, r.xer), note("cr", d.cr_value(), r.cr_value()), note("fpscr", d.fpscr, r.fpscr), note("vscr", d.vscr, r.vscr);
            note("reserved", d.reserved, r.reserved), note("reserve_ea", d.reserve_ea, r.reserve_ea);
            for (unsigned g = 0; g < 32; ++g) {
                char n[8]; std::snprintf(n, sizeof n, "r%u", g); note(n, d.gpr[g], r.gpr[g]);
                std::snprintf(n, sizeof n, "f%u", g); note(n, d.fpr[g], r.fpr[g]);
            }
            for (unsigned v = 0; v < 128; ++v)
                if (std::memcmp(&d.vr[v], &r.vr[v], sizeof d.vr[v])) { char n[8]; std::snprintf(n, sizeof n, "v%u", v); note(n, 1, 0); }
            if (at) {
                const u64 m = fault_regs_differ.fetch_add(1, std::memory_order_relaxed);
                if (m < 60 || (m & (m - 1)) == 0)
                    std::fprintf(stderr, "[fault-verify] %llu: native %s of %08llx at %llx (word %08x): site/interpreter differ:%s\n",
                                 static_cast<unsigned long long>(m + 1), fault_check.write ? "write" : "read",
                                 static_cast<unsigned long long>(fault_check.ea), static_cast<unsigned long long>(fault_check.pc), fault_check.word, what);
            }
        } else if ((c.regs.dar & 0xffffffffull) != fault_check.ea) {
            const u64 m = fault_dar.fetch_add(1, std::memory_order_relaxed);
            if (m < 40 || (m & (m - 1)) == 0)
                std::fprintf(stderr, "[fault-verify] %llu: native %s of %08llx at %llx (word %08x): the interpreter's DAR %llx (DSISR %llx)\n",
                             static_cast<unsigned long long>(m + 1), fault_check.write ? "write" : "read",
                             static_cast<unsigned long long>(fault_check.ea), static_cast<unsigned long long>(fault_check.pc), fault_check.word,
                             static_cast<unsigned long long>(c.regs.dar), static_cast<unsigned long long>(c.regs.dsisr));
        }
    }
    return n;
}
