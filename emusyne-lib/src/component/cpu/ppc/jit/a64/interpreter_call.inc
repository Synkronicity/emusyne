compiler::result compiler::d3d_call(u32 op, bool known) {
    const op_entry *e = PPC::decode(op);
    if (!known || !e || !e->exec || no_vmx_calls()) return result::end_before;
    uses_vec = true;
    return call_interpreter(op, e);
}

compiler::result compiler::call_interpreter(u32 op, const op_entry *e) {
    {
        cr_sync(); // the call clobbers CRSNAP
        write_back();
        dirty = 0;
        vr_dirty[0] = vr_dirty[1] = vr_dirty[2] = 0;
        // The guest registers in caller-saved host registers let go (the call clobbers them); the op
        // writes none.
        for (u32 g = 0; g < 32; ++g)
            if (host[g] != 0xff && host[g] <= 8) {
                free_regs[free_count++] = host[g];
                host[g] = 0xff;
                loaded &= ~(1u << g);
            }
        evicted = true; // a loop with a call does not keep its registers
        a.sub_imm(SP, SP, 16);
        a.str_off(30, SP, 0, 8);
        a.mrs_fpcr(T0);
        a.str_off(T0, SP, 8, 8);
        a.and_imm(T1, T0, ~(3ull << 22));
        a.msr_fpcr(T1);
        calls.push_back(op);
        a.mov(0, CPU);
        a.mov_imm(1, op);
        a.mov_imm(D0, reinterpret_cast<u64>(e->exec));
        budget_out();
        call_c(2);
        budget_in();
        a.ldr_off(T0, SP, 8, 8);
        a.msr_fpcr(T0);
        a.ldr_off(30, SP, 0, 8);
        a.add_imm(SP, SP, 16);
        vforget();
        d1_vbase = false;
        return result::done;
    }
}
