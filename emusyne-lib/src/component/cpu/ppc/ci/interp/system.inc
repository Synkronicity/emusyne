// ---- Special registers ----

template<bool UPPER> PPC_CI_CC void h_mftb(CI_ARGS) {
    const u64 tb = cpu->read_tb();
    gpr(cpu, c->p.r.rd) = UPPER ? tb >> 32 : tb;
    CI_NEXT;
}
PPC_CI_CC void h_mflr(CI_ARGS) { gpr(cpu, c->p.r.rd) = cpu->regs.lr; CI_NEXT; }
PPC_CI_CC void h_mfctr(CI_ARGS) { gpr(cpu, c->p.r.rd) = cpu->regs.ctr; CI_NEXT; }
PPC_CI_CC void h_mtlr(CI_ARGS) { cpu->regs.lr = gpr(cpu, c->p.r.rd); CI_NEXT; }
PPC_CI_CC void h_mtctr(CI_ARGS) { cpu->regs.ctr = gpr(cpu, c->p.r.rd); CI_NEXT; }
PPC_CI_CC void h_mfcr(CI_ARGS) { gpr(cpu, c->p.r.rd) = cpu->regs.cr_value(); CI_NEXT; }
// mtcrf (and mtocrf): the fields FXM names, its mask in imm.
PPC_CI_CC void h_mtcrf(CI_ARGS) {
    const u32 mask = static_cast<u32>(c->p.r.imm);
    cpu->regs.set_cr_value((cpu->regs.cr_value() & ~mask) | (static_cast<u32>(gpr(cpu, c->p.r.rd)) & mask));
    CI_NEXT;
}
// The CR's logical instructions (their bits' numbers in rd, ra, rb) and mcrf (its fields in rd, ra), as ppc_ops.cpp's. The
// hypervisor's keyed code stays the CI's (specialise's `keyed`), and its hash loops are full of them: each had been a trip to the
// interpreter, 80% of them all in Red Dead Redemption's town.
enum class cr_op : u8 { and_, andc, or_, orc, xor_, nand, nor, eqv };
template<cr_op OP> PPC_CI_CC void h_cr_logical(CI_ARGS) {
    const auto bit = [&](u32 n) { return (cpu->regs.crf[n >> 2] >> (3 - (n & 3)) & 1) != 0; };
    const bool a = bit(c->p.r.ra), b = bit(c->p.r.rb);
    bool v;
    if constexpr (OP == cr_op::and_) v = a && b;
    else if constexpr (OP == cr_op::andc) v = a && !b;
    else if constexpr (OP == cr_op::or_) v = a || b;
    else if constexpr (OP == cr_op::orc) v = a || !b;
    else if constexpr (OP == cr_op::xor_) v = a != b;
    else if constexpr (OP == cr_op::nand) v = !(a && b);
    else if constexpr (OP == cr_op::nor) v = !(a || b);
    else v = a == b;
    const u8 m = static_cast<u8>(1u << (3 - (c->p.r.rd & 3)));
    u8 &f = cpu->regs.crf[c->p.r.rd >> 2];
    f = v ? static_cast<u8>(f | m) : static_cast<u8>(f & ~m);
    CI_NEXT;
}
PPC_CI_CC void h_mcrf(CI_ARGS) { cpu->regs.crf[c->p.r.rd] = cpu->regs.crf[c->p.r.ra]; CI_NEXT; }
// dcbt, dcbtst, dcbf, dcbst: no caches are modelled (reported once, as the block is built).
PPC_CI_CC void h_no_cache(CI_ARGS) { CI_NEXT; }
// SPRs that are only storage (core::read_spr and write_spr do no more than move the field): a
// thread's own, or (read only) the core pair's shared. The hypervisor's vectors move these at every
// interrupt and call; each had left the CI for the interpreter.
template<u64 regs_t::*F> PPC_CI_CC void h_mfspr_own(CI_ARGS) { gpr(cpu, c->p.r.rd) = cpu->regs.*F; CI_NEXT; }
template<u64 regs_t::*F> PPC_CI_CC void h_mtspr_own(CI_ARGS) { cpu->regs.*F = gpr(cpu, c->p.r.rd); CI_NEXT; }
PPC_CI_CC void h_mfsprg(CI_ARGS) { gpr(cpu, c->p.r.rd) = cpu->regs.sprg[c->p.r.imm]; CI_NEXT; }
PPC_CI_CC void h_mtsprg(CI_ARGS) { cpu->regs.sprg[c->p.r.imm] = gpr(cpu, c->p.r.rd); CI_NEXT; }
PPC_CI_CC void h_mfhsprg(CI_ARGS) { gpr(cpu, c->p.r.rd) = cpu->regs.hsprg[c->p.r.imm]; CI_NEXT; }
PPC_CI_CC void h_mthsprg(CI_ARGS) { cpu->regs.hsprg[c->p.r.imm] = gpr(cpu, c->p.r.rd); CI_NEXT; }
PPC_CI_CC void h_mftlba(CI_ARGS) { gpr(cpu, c->p.r.rd) = cpu->regs.tlb_access[c->p.r.imm]; CI_NEXT; }
PPC_CI_CC void h_mttlba(CI_ARGS) { cpu->regs.tlb_access[c->p.r.imm] = gpr(cpu, c->p.r.rd); CI_NEXT; }
// TLB_Index (947): kept, then the entry it names read into TLB_VPN and TLB_RPN (core::tlb_select, a
// read of the shared TLB), as the interpreter's write_spr. The hypervisor's software TLB reload
// writes it on every miss: 11% of the interpreter's exits at Dishonored's boat.
PPC_CI_CC void h_mttlb_index(CI_ARGS) {
    cpu->regs.tlb_access[1] = gpr(cpu, c->p.r.rd);
    cpu->tlb_select();
    CI_NEXT;
}
// TLB_VPN (948): kept, then the entry TLB_Index names committed (core::tlb_commit), as the
// interpreter's write_spr; the hypervisor's software TLB reload writes it on every miss (12% of the
// interpreter's exits at Dishonored's boat). The commit's notices reach the machine (its pages
// revoked, or a new generation) and the engine (device specializations). The block ends here and
// the chain leaves for the run loop (exit_kind::mode: nothing interpreted), the PC at the next
// instruction, so that the loop takes up what the commit changed: the context's key, the epoch, the
// specializations, and the layer's window, which can move between views (a chain that went on
// dispatching kept the old one: Dishonored's kernel took an access violation, 2026-12-10).
PPC_CI_CC void h_mttlb_vpn(CI_ARGS) {
    cpu->regs.tlb_access[2] = gpr(cpu, c->p.r.rd);
    cpu->tlb_commit();
    cpu->regs.pc = c[1].p.exit.next | key_of(cpu);
    rs->at = c;
    rs->left_op = 0x7c14eba6; // mtspr 948
    if (const auto on = engine::go_on(*cpu, rs, exit_kind::mode); on.p) CI_GO_ON(on);
    rs->exit = exit_kind::mode;
}
// An instruction that changes the MSR (rfid, hrfid, sc with LEV 0 or 1, mtmsr, mtmsrd), run in place
// by the interpreter's own function (its table entry's, kept in the cell) with CIA and the PC as
// core::run sets them, then the block ends and the chain leaves for the run loop: the context the
// loop selects next follows the new MSR, and where EE is now set the machine is asked first for a
// pending interrupt (exit_kind::ee), as core::run asks after the instruction. None of them accesses
// memory, so none faults; nothing is fetched or decoded again. The hypervisor's returns (rfid at
// 0x11F0, 0xA0C, 0x578), the kernel's system calls (sc at 0x8007613C) and its mtmsr (0x8007545C) had
// been ~45% of the interpreter's exits at Dishonored's boat. The extension cell: the word and its
// address.
PPC_CI_CC void h_msr_leave(CI_ARGS) {
    const u64 here = c[1].p.jump.next | key_of(cpu);
    cpu->cia = here;
    cpu->regs.pc = cpu->next_address(here + 4);
    reinterpret_cast<exec_fn>(c->p.raw)(*cpu, c[1].p.jump.target);
    rs->at = c;
    rs->left_op = c[1].p.jump.target;
    if (const auto on = engine::go_on(*cpu, rs, cpu->ee_check ? exit_kind::ee : exit_kind::mode); on.p) CI_GO_ON(on);
    if (cpu->ee_check) {
        cpu->ee_check = false;
        rs->exit = exit_kind::ee;
    } else rs->exit = exit_kind::mode;
}
// An instruction of registers alone (the FPU's and VMX's arithmetic, moves of their status, the decrementer, icbi), run in place
// by the interpreter's own function, as h_msr_leave does but with the block going on after it: nothing fetched or decoded.
// Where it took an interrupt (its unit off: the kernel switches both lazily) or changed a mode chains are entered by (the
// rounding, FPSCR[NI], VSCR[NJ]), the rest of the block's charge comes back and the chain goes on from there. The cell holds
// the function and, in its top 16 bits, that charge; the extension the word and its address.
constexpr u64 EXEC_FN = 0xffff'ffff'ffffull;
inline u32 chain_modes(const core *cpu) { return (cpu->regs.fpscr & 7) | ((cpu->regs.vscr >> 16) & 1) << 3; }
PPC_CI_CC void h_exec(CI_ARGS) {
    const u64 entered = cpu->regs.pc, here = c[1].p.jump.next | key_of(cpu), next = cpu->next_address(here + 4);
    const u32 modes = chain_modes(cpu);
    cpu->cia = here;
    cpu->regs.pc = next;
    {
        const nearest_scope nearest;
        reinterpret_cast<exec_fn>(c->p.raw & EXEC_FN)(*cpu, c[1].p.jump.target);
    }
    if (cpu->regs.pc == next && chain_modes(cpu) == modes) [[likely]] {
        cpu->regs.pc = entered;
        CI_NEXT2;
    }
    rs->budget += static_cast<i64>(c->p.raw >> 48);
    rs->at = c;
    if (const auto on = engine::go_on(*cpu, rs, cpu->regs.pc == next ? exit_kind::mode : exit_kind::none); on.p) CI_GO_ON(on);
    rs->exit = exit_kind::mode;
}
// A load or store of the FPU's or VMX's: with the unit off its unavailable interrupt, else the interpreter's (h_interp).
template<u64 UNIT, u32 VECTOR> PPC_CI_CC void h_unit_memory(CI_ARGS) {
    if ((cpu->regs.msr & UNIT) || rs->budget <= 0 || !engine::in_place()) CI_TAIL h_interp(PPC_CI_ORDER(cpu, c, rs, ap));
    const u64 here = c->p.exit.next | key_of(cpu);
    cpu->cia = here;
    cpu->regs.pc = cpu->next_address(here + 4);
    cpu->interrupt(VECTOR, here, 0);
    --rs->budget;
    rs->at = c;
    if (const auto on = engine::go_on(*cpu, rs, exit_kind::none); on.p) CI_GO_ON(on);
    rs->exit = exit_kind::mode;
}
PPC_CI_CC void h_mfhid(CI_ARGS) { gpr(cpu, c->p.r.rd) = cpu->shared->hid[c->p.r.imm]; CI_NEXT; }
template<u64 core_shared::*F> PPC_CI_CC void h_mfspr_shared(CI_ARGS) { gpr(cpu, c->p.r.rd) = cpu->shared->*F; CI_NEXT; }
// sync (lwsync, ptesync), eieio: a host fence, as the interpreter's op_sync.
PPC_CI_CC void h_sync(CI_ARGS) {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    CI_NEXT;
}
