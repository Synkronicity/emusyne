// hostcall from native code (compiler::emit): the machine's call, its cycles off the budget, as the
// CI's h_hostcall. 1 where it ran (the PC is where it goes on), 0 where the machine has none.
static u64 host_call_from_native(core *c, u64 op, u64 cia, i64 *budget, void *state) {
    u64 cycles;
    call_out();
    native_host_call = true;
    const bool ran = run_host_call(*c, static_cast<u32>(op), cia, cycles);
    native_host_call = false;
    if (ran) *budget -= static_cast<i64>(cycles);
    return called_out(state, ran);
}
