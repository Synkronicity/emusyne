// The JIT's free running mftb (jit::layout::read_tb): the machine's live time base.
u64 jit_read_tb(core *cpu) { return cpu->read_tb(); }

// The JIT's device access (jit::layout::io_access): h_io_load's and h_io_store's work, called from
// native code with the guest registers in memory. 1 where it completed; 0 where the translation
// faulted or the machine refused it, the instruction then left to the interpreter.
u32 jit_io_access(core *cpu, run_state *rs, u64 shape) {
    const u32 rd = (shape >> 16) & 31, ra = (shape >> 21) & 31, rb = (shape >> 26) & 31, size = (shape >> 31) & 15;
    const bool sign = shape >> 35 & 1, rev = shape >> 36 & 1, store = shape >> 37 & 1, indexed = shape >> 38 & 1,
               update = shape >> 39 & 1, zero = shape >> 40 & 1, sf = shape >> 41 & 1;
    const u64 base = zero ? 0 : cpu->regs.gpr[ra];
    const u64 ea = base + (indexed ? cpu->regs.gpr[rb] : static_cast<u64>(static_cast<i64>(static_cast<i16>(shape & 0xffff))));
    const u64 at = sf ? ea : zext32(ea);
    const jit::access_desc k{size, sign, rev, store, false, indexed, update};
    const auto reversed = [&](u64 v) {
        return k.size == 2 ? swap<2>(v) : k.size == 4 ? swap<4>(v) : k.size == 8 ? swap<8>(v) : v;
    };
    if (k.store) {
        const u64 v = cpu->regs.gpr[rd];
        if (!io_write_nearest(rs, *cpu, at, k.size, k.rev ? reversed(v) : v) || cpu->stopped) return 0;
    } else {
        u64 raw;
        if (!io_read_nearest(rs, *cpu, at, k.size, raw) || cpu->stopped) return 0;
        u64 v = k.rev ? reversed(raw) : raw;
        if (k.sign) v = k.size == 2 ? extend<2>(v) : k.size == 4 ? extend<4>(v) : v;
        cpu->regs.gpr[rd] = v;
    }
    if (k.update) cpu->regs.gpr[ra] = ea;
    return 1;
}

// The same for the direct tier, which goes on in the run state it is given (jit::called_out).
u64 jit_io_access_on(core *cpu, run_state *rs, u64 shape) {
    jit::call_out();
    const bool done = jit_io_access(cpu, rs, shape);
    return jit::called_out(rs, done);
}
