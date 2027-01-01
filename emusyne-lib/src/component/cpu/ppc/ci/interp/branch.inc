// ---- Branches: the block's last instruction; the extension cell holds the target and the next ----

enum ctr_mode : u8 { CTR_NONE, CTR_NZ, CTR_Z };
enum cond_mode : u8 { COND_ALWAYS, COND_SET, COND_CLEAR };

template<bool SF, ctr_mode CTR> inline u64 ctr_ok(core *cpu) {
    if constexpr (CTR == CTR_NONE) return 1;
    else {
        const u64 ctr = --cpu->regs.ctr;
        const u64 zero = (SF ? ctr : zext32(ctr)) == 0;
        return CTR == CTR_Z ? zero : zero ^ 1;
    }
}
template<cond_mode COND> inline u64 cond_ok(const core *cpu, const cell *c) {
    if constexpr (COND == COND_ALWAYS) return 1;
    else {
        const u64 bit = (cpu->regs.crf[c->p.bc.field] >> c->p.bc.bit_shift) & 1;
        return COND == COND_SET ? bit : bit ^ 1;
    }
}

// b: its link cell c[2]; bc: c[2] taken, c[3] not. KEY (a keyed block's): the entry PC's key put
// back into the return address, the next instruction's address and a relative target (an absolute
// one, AA, has none).
template<bool KEY> inline u64 key_here(const core *cpu) { return KEY ? key_of(cpu) : 0; }
template<bool KEY> inline u64 key_target(const cell *c, u64 key) { return KEY && !c->p.bc.absolute ? key : 0; }
template<bool LK, bool KEY> PPC_CI_CC void h_b(CI_ARGS) {
    const u64 key = key_here<KEY>(cpu);
    if constexpr (LK) cpu->regs.lr = c[1].p.jump.next | key;
    CI_DISPATCH_LINK(c[1].p.jump.target | key_target<KEY>(c, key), &c[2]);
}
template<bool SF, ctr_mode CTR, cond_mode COND, bool LK, bool KEY> PPC_CI_CC void h_bc(CI_ARGS) {
    const u64 key = key_here<KEY>(cpu);
    const u64 taken = ctr_ok<SF, CTR>(cpu) & cond_ok<COND>(cpu, c);
    if constexpr (LK) cpu->regs.lr = c[1].p.jump.next | key;
    CI_DISPATCH_LINK(taken ? c[1].p.jump.target | key_target<KEY>(c, key) : c[1].p.jump.next | key, &c[taken ? 2 : 3]);
}
template<bool SF, ctr_mode CTR, cond_mode COND, bool LK, bool KEY> PPC_CI_CC void h_bclr(CI_ARGS) {
    const u64 key = key_here<KEY>(cpu);
    const u64 target = SF ? cpu->regs.lr & ~3ull : zext32(cpu->regs.lr & ~3ull);
    const u64 taken = ctr_ok<SF, CTR>(cpu) & cond_ok<COND>(cpu, c);
    if constexpr (LK) cpu->regs.lr = c[1].p.jump.next | key;
    CI_DISPATCH(taken ? target : c[1].p.jump.next | key, SF);
}
template<bool SF, cond_mode COND, bool LK, bool KEY> PPC_CI_CC void h_bcctr(CI_ARGS) {
    const u64 key = key_here<KEY>(cpu);
    const u64 target = SF ? cpu->regs.ctr & ~3ull : zext32(cpu->regs.ctr & ~3ull);
    const u64 taken = cond_ok<COND>(cpu, c);
    if constexpr (LK) cpu->regs.lr = c[1].p.jump.next | key;
    CI_DISPATCH(taken ? target : c[1].p.jump.next | key, SF);
}

// hostcall: the machine's call from the block (run_host_call, as the x86 tiers' 0F FF), then on to
// the pc it set, as bclr goes on to LR (its upper word checked in 64-bit mode). Where the machine
// has no such call, the interpreter runs it (and stops). The call's cycles come off the budget, as
// the instructions it stands for would have. The extension cell: the word and its address.
template<bool SF> PPC_CI_CC void h_hostcall(CI_ARGS) {
    u64 cycles;
    if (!run_host_call(*cpu, c[1].p.jump.target, c[1].p.jump.next | key_of(cpu), cycles)) [[unlikely]] {
        rs->at = c;
        rs->exit = exit_kind::interp;
        return;
    }
    rs->budget -= static_cast<i64>(cycles); // the run loop counts it as run
    CI_DISPATCH(cpu->regs.pc, SF);
}
