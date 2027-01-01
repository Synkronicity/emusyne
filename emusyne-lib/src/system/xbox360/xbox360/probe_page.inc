// A page's translation the TLB does not hold (a memory dump's): the hypervisor's own miss handler
// run for it on a scratch thread, a copy of `with`'s registers and its core's settings with an empty
// TLB, RAM read as real mode's (the address's view and key bits dropped), its stores dropped, until
// it commits a TLB entry (the page's real address and size: true) or returns to the guest without
// one (no mapping: false).
bool core::probe_page(const PPC::core &with, u64 ea, u64 &real, u32 &shift) {
    static PPC::core *probe = new PPC::core;
    PPC::core &p = *probe;
    p.own_shared.reset();
    for (u32 i = 0; i < 7; ++i) p.own_shared.hid[i] = with.shared->hid[i];
    p.own_shared.lpcr = with.shared->lpcr;
    p.own_shared.lpidr = with.shared->lpidr;
    p.own_shared.hrmor = with.shared->hrmor;
    p.own_shared.ctrl = with.shared->ctrl;
    p.shared = &p.own_shared;
    p.regs = with.regs;
    p.second_thread = with.second_thread;
    p.own_time = false;
    p.stopped = p.suspended = false;
    p.trace = 0;
    p.hit_count = 0;
    p.census = nullptr;
    p.mem = {};
    p.mem.ctx = this;
    p.mem.read = [](void *ctx, u64 a, u32 size) -> u64 {
        const core &m = *static_cast<core *>(ctx);
        const u64 at = a & 0x1fffffffull;
        u64 v = 0;
        for (u32 i = 0; i < size && at + i < RAM_SIZE; ++i) v = (v << 8) | m.ram[at + i];
        return v;
    };
    p.mem.write = [](void *, u64, u32, u64) {};
    p.mem.fetch = [](void *ctx, u64 a) -> u32 {
        const core &m = *static_cast<core *>(ctx);
        const u64 at = a & 0x1fffffffull;
        return at + 4 <= RAM_SIZE ? u32{m.ram[at]} << 24 | u32{m.ram[at + 1]} << 16 | u32{m.ram[at + 2]} << 8 | m.ram[at + 3] : 0;
    };
    p.mem.mapping_changed = [](void *, const PPC::mapping_change &) {};
    p.mem.time_base = [](void *, PPC::core &) -> u64 { return 0; };
    p.mem.dec_written = [](void *, PPC::core &) {};
    p.mem.code_invalidated = [](void *, u64) {};
    p.mem.external_check = [](void *, PPC::core &) {};
    p.mem.ctrl_written = [](void *, PPC::core &, u32) {};
    p.mem.store_conditional = [](void *, PPC::core &, u64, u32, u64, u64, bool &stored) {
        stored = true;
        return true;
    };
    p.mem.host_call = [](void *, PPC::core &, u32, u64 &) { return false; };
    PPC::core::segment seg;
    if (!p.segment_lookup(ea, false, seg)) return false;
    p.regs.dar = ea;
    p.regs.dsisr = PPC::DSISR_NOT_FOUND;
    p.tlb_miss_hint(seg.vsid, ea, seg.shift);
    p.interrupt(PPC::VEC_DSI, p.regs.pc, 0);
    for (u32 n = 0; n < 4096 && !p.stopped; ++n) {
        p.run(1);
        if (p.own_shared.tlb_valid_count) {
            for (const PPC::tlb_entry &e : p.own_shared.tlb)
                if (e.valid()) {
                    shift = e.shift;
                    real = e.rpn & 0x3fffffff000ull & ~((u64{1} << e.shift) - 1);
                    return true;
                }
            return false;
        }
        if (!(p.regs.msr & PPC::MSR_HV)) return false; // back to the guest: its own page fault
    }
    return false;
}
