// ---- The miss record: what an empty slot holds ----

const cell miss_cell{&h_miss, {}};
// Its entry a lookup stub once the JIT's lookups enter 4 bytes in (engine::entry_of).
block::p_record miss_record{&miss_cell, &h_miss, {0, 0}};
const cell *guarded_miss() { return &miss_cell; }
// Native code stopped at a guard because its thread was asked to leave (jit::ask_leave), its registers the core's and nothing
// of the block at the pc run: its interrupts taken in place where that is all, else out for the loop's caller.
PPC_CI_CC void h_asked(PPC_CI_ORDER(cpu_at cpu, const cell *, run_state *rs, u8 *)) {
    engine::chain_fpcr_back(); // (a loop's guard may stop in VMX's MXCSR)
    if (rs->budget > 0 && cpu->mem.asked_in_place && cpu->mem.asked_in_place(cpu->mem.ctx, *cpu)) {
        if (const auto on = engine::go_on(*cpu, rs, exit_kind::event); on.p) CI_GO_ON(on);
        rs->exit = exit_kind::mode;
        return;
    }
    rs->exit = exit_kind::event;
}
// A trace stopped at its guard before the first instruction of a unit (on_guard; the registers are the core's, the pc its): the
// unit's unavailable interrupt. With the unit on (FPSCR[NI], VSCR[NJ]) the loop's guard case runs it.
template<u64 UNIT, u32 VECTOR> PPC_CI_CC void h_unit_off(PPC_CI_ORDER(cpu_at cpu, const cell *, run_state *rs, u8 *)) {
    engine::chain_fpcr_back(); // (VMX's traces run in an MXCSR of their own)
    rs->at = nullptr;
    if ((cpu->regs.msr & UNIT) || rs->budget <= 0) {
        rs->exit = exit_kind::guard;
        return;
    }
    const u64 here = cpu->regs.pc;
    cpu->cia = here;
    cpu->regs.pc = cpu->next_address(here + 4);
    cpu->interrupt(VECTOR, here, 0);
    --rs->budget;
    engine::note_unit_trap();
    if (const auto on = engine::go_on(*cpu, rs, exit_kind::none); on.p) CI_GO_ON(on);
    rs->exit = exit_kind::mode;
}
block::p_record go_pc64_record{&miss_cell, &h_go_pc64, {0, 0}}, go_ee_record{&miss_cell, &h_go_ee, {0, 0}},
    go_mode_record{&miss_cell, &h_go_mode, {0, 0}};
