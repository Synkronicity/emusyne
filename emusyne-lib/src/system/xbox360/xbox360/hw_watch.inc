// A watchpoint's hit, on the vCPU's thread outside the VM, before the access: its guest pc (a native
// code site's, else the interpreter's instruction on this thread) and the doubleword there.
void core::hw_watch_hit(void *opaque, unsigned vcpu, u64 pc, u64 address, bool write) {
    auto &m = *static_cast<core *>(opaque);
    auto &w = m.hw_watch;
    u64 guest = 0;
    const bool native = m.ci.guest_pc_at(pc, guest);
    const PPC::core *c = tls_cpu;
    if (!native && c) guest = c->cia;
    const std::lock_guard held(w.lock);
    if (w.off) return;
    u64 physical = ~0ull;
    if (u32 at{}; PPC::host_mmu::watched_physical(address, at, w.unplaced)) physical = at;
    // XBOX360_HW_WATCH_GUARDED=1: only writes to the page while a resolve kept on the GPU holds it (its mappings
    // revoked: none should get there but the release itself), the rest let by unprinted and outside the budget.
    static const bool guarded_only = test_env("XBOX360_HW_WATCH_GUARDED") != nullptr;
    if (guarded_only) {
        static u64 free_writes = 0;
        if (!write || physical == ~0ull || !m.kept_page(static_cast<u32>(physical))) {
            ++free_writes;
            return;
        }
        static u32 lines = 0;
        if (lines++ < 200)
            std::fprintf(stderr, "[hw watch] WHILE GUARDED: frame %llu, %.2f ms: vcpu %u thread %d, guest pc %08llx (%s), host pc %#llx, at %08llx by the view %#llx; "
                                 "%llu writes let by before\n", static_cast<unsigned long long>(m.frames), 1e3 * static_cast<double>(m.host_clock.counter()) / static_cast<double>(m.host_clock.counter_hz), vcpu, c ? static_cast<int>(c->regs.pir) : -1,
                         static_cast<unsigned long long>(guest), native ? "native code" : c ? "interpreter" : "no guest thread", static_cast<unsigned long long>(pc),
                         static_cast<unsigned long long>(physical), static_cast<unsigned long long>(address), static_cast<unsigned long long>(free_writes));
    }
    // No guest thread on this vCPU (the emulator's own work): counted apart, outside the budget.
    if (!native && !c) {
        ++w.own;
        return;
    }
    u8 before[8]{};
    if (physical != ~0ull && m.ram) std::memcpy(before, m.ram + (physical & ~7ull), 8);
    ++w.hits;
    const bool first = !w.by_pc.count(guest);
    auto &counts = w.by_pc[guest];
    ++counts[write ? 1 : 0];
    // A guest pc's first hit: its code around it, read through the hitting thread's own translation
    // (the thread stopped at the access: its state as it ran), and its registers.
    if (first && c && w.by_pc.size() <= 64) {
        std::fprintf(stderr, "[hw watch] guest pc %08llx's code (thread %u, msr %016llx):\n", static_cast<unsigned long long>(guest),
                     static_cast<unsigned>(c->regs.pir), static_cast<unsigned long long>(c->regs.msr));
        for (u64 ea = guest - 4 * 40; ea <= guest + 4 * 12; ea += 4) {
            const translation tr = m.translate(ea, access::fetch);
            if (tr.what != translation::kind::ram || tr.physical + 4 > RAM_SIZE) {
                std::fprintf(stderr, "[hw watch]   %08llx (does not translate)\n", static_cast<unsigned long long>(ea));
                continue;
            }
            const u8 *b = m.ram + tr.physical;
            const u32 op = u32{b[0]} << 24 | u32{b[1]} << 16 | u32{b[2]} << 8 | b[3];
            char text[80];
            PPC::disassemble(op, ea, text, sizeof text);
            std::fprintf(stderr, "[hw watch]   %s%08llx %08x %s\n", ea == guest ? ">" : " ", static_cast<unsigned long long>(ea), op, text);
        }
    }
    // Each pc's first 8 hits; XBOX360_HW_WATCH_ALL=1: every hit, with the guest's software thread (the
    // KTHREAD its processor control region names at PCR+0x100, r13 the PCR) and its LR (as last
    // stored: native code may hold a newer one in a host register).
    static const bool every = test_env("XBOX360_HW_WATCH_ALL") != nullptr;
    u32 kthread = 0;
    if (every && c) {
        const translation tr = m.translate(static_cast<u32>(c->regs.gpr[13]) + 0x100u, access::read);
        if (tr.what == translation::kind::ram && tr.physical + 4 <= RAM_SIZE) {
            const u8 *b = m.ram + tr.physical;
            kthread = u32{b[0]} << 24 | u32{b[1]} << 16 | u32{b[2]} << 8 | b[3];
        }
    }
    // With every hit: each guest thread's first hit from each caller (its LR), its back chain (from r1
    // as last stored: native code's frames above it hold).
    static std::set<std::pair<u32, u32>> chained;
    const bool chain = every && c && kthread && chained.emplace(kthread, static_cast<u32>(c->regs.lr)).second && chained.size() <= 64;
    if (counts[0] + counts[1] <= 8 || every)
        std::fprintf(stderr,
                     "[hw watch] vcpu %u thread %d %s at guest pc %08llx (%s, host pc %#llx): physical %08llx, its doubleword before "
                     "%02x%02x%02x%02x %02x%02x%02x%02x; kthread %08x lr %08llx\n",
                     vcpu, c ? static_cast<int>(c->regs.pir) : -1, write ? "write" : "read", static_cast<unsigned long long>(guest),
                     native ? "native code" : "interpreter", static_cast<unsigned long long>(pc), static_cast<unsigned long long>(physical),
                     before[0], before[1], before[2], before[3], before[4], before[5], before[6], before[7], kthread,
                     c ? static_cast<unsigned long long>(c->regs.lr) : 0ull);
    if (chain) m.print_back_chain(c->regs.gpr[1]);
    if (w.hits >= w.budget) {
        w.off = true;
        PPC::host_mmu::unwatch();
        std::fprintf(stderr, "[hw watch] %llu hits: the watchpoints cleared\n", static_cast<unsigned long long>(w.hits));
    }
}

void core::hw_watch_report() {
    const std::lock_guard held(hw_watch.lock);
    if (!hw_watch.bytes) return;
    std::vector<std::pair<u64, std::array<u64, 2>>> rows(hw_watch.by_pc.begin(), hw_watch.by_pc.end());
    std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.second[0] + a.second[1] > b.second[0] + b.second[1]; });
    std::fprintf(stderr, "[xbox360] XBOX360_HW_WATCH: %llu hits by %zu guest pcs (%llu with no guest thread; %llu views found no watchpoint)%s\n",
                 static_cast<unsigned long long>(hw_watch.hits), rows.size(), static_cast<unsigned long long>(hw_watch.own),
                 static_cast<unsigned long long>(hw_watch.unplaced), hw_watch.off ? ", cleared at the budget" : "");
    for (size_t k = 0; k < rows.size() && k < 60; ++k)
        std::fprintf(stderr, "[xbox360]   pc %08llx: %llu reads, %llu writes\n", static_cast<unsigned long long>(rows[k].first),
                     static_cast<unsigned long long>(rows[k].second[0]), static_cast<unsigned long long>(rows[k].second[1]));
}
