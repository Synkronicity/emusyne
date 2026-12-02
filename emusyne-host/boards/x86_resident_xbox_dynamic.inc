// The Xbox's dynamic timing: its timer, wake, checkpoint and the REP stop, on an x86-64 resident host. A fragment: included inside the
// adapter's unnamed namespace, where code_memory, unprotect_checkpoint, resume_in_c,
// timer_registers and fault_context are the host's.
XBOX::core *dynamic_xbox{};
fault_context rep_stop_pending{};
uint64_t rep_stops{};
[[noreturn]] void rep_stop_continuation(XBOX::core *xbox) {
    fault_context saved = rep_stop_pending;
    uint64_t xmm_low[16];
    for (size_t n = 0; n < 16; ++n)
        std::memcpy(&xmm_low[n], saved.fxsave.data() + 160 + 16 * n, sizeof(uint64_t));
    xbox->cpu.native_rep_stop(saved.gpr.data(), saved.pc, xmm_low, &saved.flags, saved.fxsave.data());
}

uint64_t xbox_dynamic_timer(void *opaque, uint64_t pc, uint64_t counter, const timer_registers &registers) {
    auto *xbox = static_cast<XBOX::core *>(opaque);
    const bool generated = code_memory::contains(pc, 4);
    const bool guest = generated && registers.context && xbox->cpu.native_guest_code(pc);
    const uint64_t next = xbox->dynamic_timer_interrupt(pc, counter, generated, registers, guest);
    // A real CPU takes an interrupt inside a REP, between its iterations; the REP resumes at its EIP.
    if (next && xbox->dynamic.timer_stop && generated && registers.context &&
        xbox->cpu.native_rep_stop_site(pc)) {
        fault_context &context = *registers.context;
        rep_stop_pending = context;
        context.flags &= ~(uint64_t{1} << 10);
        resume_in_c(context, xbox, &rep_stop_continuation);
        rep_stops++;
        return 0;
    }
    return next;
}

uint64_t xbox_renderer_wake(void *opaque, uint64_t pc, uint64_t counter, const timer_registers &registers) {
    auto *xbox = static_cast<XBOX::core *>(opaque);
    const bool guest = code_memory::contains(pc, 4) && registers.context && xbox->cpu.native_guest_code(pc);
    if (!xbox->dynamic_renderer_woke(guest)) return 0;
    return xbox_dynamic_timer(opaque, pc, counter, registers);
}

bool xbox_dynamic_checkpoint(void *opaque, uint64_t address, fault_context &context) {
    auto *xbox = static_cast<XBOX::core *>(opaque);
    const auto offset = static_cast<u32>(address - reinterpret_cast<uint64_t>(xbox->checkpoint_page()));
    if (offset == X86::dynamic_exit_checkpoint_offset) {
        // mov [r15-40],r13; jmp rel32
        const auto *code = reinterpret_cast<const uint8_t *>(context.pc);
        if (code[0] != 0x4d || code[1] != 0x89 || code[2] != 0x6f || code[3] != 0xd8 ||
            code[4] != 0xe9) return false;
        xbox->dynamic.checkpoints++;
        context.pc += 9;
    } else xbox->dynamic_checkpoint(offset, context.pc, context.gpr.data());
    unprotect_checkpoint();
    return true;
}
