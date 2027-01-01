// A device cell just demoted (under the lock, c's registers as before the access): its site kept
// where the machine keeps that register in host memory, in either mode (a cell the boot's fixed clock
// demoted is specialized once free running); specs are made from it only free running (build_trace:
// the fixed clock's device accesses stay the machine's, exact).
void engine::note_io_spec(core &c, u32 at_physical, u32 op, bool sf) {
    if (!m.native_io) return;
    jit::access_desc k;
    if (!jit::describe_access(op, k)) return;
    const u32 ra = (op >> 16) & 31, rb = (op >> 11) & 31;
    const u64 base = ra == 0 && !k.update ? 0 : c.regs.gpr[ra];
    const u64 d = k.indexed ? c.regs.gpr[rb] : static_cast<u64>(static_cast<i64>(static_cast<i16>(k.ds ? (op & 0xfffc) : (op & 0xffff))));
    const u64 ea = sf ? base + d : zext32(base + d);
    jit::io_spec s;
    if (!m.native_io(m.opaque, c, ea, k.size, k.store, s)) return; // not a register it keeps
    io_sites[at_physical] = {ea, k.size, k.store};
    // Every page of the run, for io_specs_stale (a thread's registers at the controller share one).
    for (u32 r = 0; r < s.count; ++r) {
        const u64 at = (s.ea + u64{r} * s.ea_stride) & ~0xfffull;
        const u32 n = spec_ea_count.load(std::memory_order_relaxed);
        bool known = false;
        for (u32 i = 0; i < n && i < spec_eas.size(); ++i) known |= spec_eas[i].load(std::memory_order_relaxed) == at;
        if (known) continue;
        if (n < spec_eas.size()) spec_eas[n].store(at, std::memory_order_relaxed);
        spec_ea_count.store(n + 1, std::memory_order_release);
    }
}

// A translation changed: every specialized cell forgotten, and the blocks built from its page (under
// the lock, at the loop's top).
void engine::forget_io_specs() {
    const u64 before = stats.invalidated_blocks;
    std::unordered_set<u32> pages;
    pages.swap(spec_pages);
    for (u32 page : pages) invalidate_page(page, gone::SPECS);
    ++stats.io_specs_forgotten;
    stats.io_specs_blocks += stats.invalidated_blocks - before;
}
