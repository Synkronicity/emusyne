// The PC's dynamic timing: its timer and its checkpoint, on an x86-64 resident host. A fragment: included inside the
// adapter's unnamed namespace, where code_memory, unprotect_checkpoint, resume_in_c,
// timer_registers and fault_context are the host's.
PC::core *dynamic_pc{};
uint64_t dynamic_timer(void *opaque, uint64_t pc, uint64_t counter, const timer_registers &registers) {
    auto *core = static_cast<PC::core *>(opaque);
    return core->dynamic_timer_interrupt(pc, counter, code_memory::contains(pc, 4), registers);
}

bool dynamic_checkpoint(void *opaque, uint64_t address, fault_context &context) {
    auto *core = static_cast<PC::core *>(opaque);
    const auto page = reinterpret_cast<uint64_t>(core->cpu.checkpoint_page());
    core->dynamic_service.checkpoints++;
    const auto offset = static_cast<u32>(address - page);
    const auto *code = reinterpret_cast<const uint8_t *>(context.pc);
    if (offset == X86::dynamic_exit_checkpoint_offset) {
        // mov [r15-40],r13; jmp rel32
        if (code[0] != 0x4d || code[1] != 0x89 || code[2] != 0x6f || code[3] != 0xd8 ||
            code[4] != 0xe9) return false;
        context.pc += 9;
    } else {
#if EMUSYNE_HAS_CORE(pc)
        core->cpu.visit([&](auto &cpu) {
            cpu.dynamic_checkpoint(offset, context.pc, context.gpr.data());
        });
#else
        return false;
#endif
    }
    unprotect_checkpoint();
    return true;
}
