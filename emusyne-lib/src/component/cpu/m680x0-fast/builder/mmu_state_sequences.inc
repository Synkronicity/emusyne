template<M68x_kinds cpukind>
void core<cpukind>::build_mmu_state_sequences()
{
    core<cpukind> &cpu = *this;
    if constexpr (cpukind == M68K_M68040) {
        // PFLUSHN/PFLUSH (An) (f500/f508+An), PFLUSHAN/PFLUSHA (f510/f518), PTESTW/PTESTR
        // (An) (f548/f568+An).
        {
            u16 seq = push_uop(cpu, UOP_PFLUSH);
            push_pf_tail_no_write(cpu);
            for (u32 op = 0xF500; op < 0xF520; op++) opcode_seq[op] = seq;
        }
        for (u32 wr = 0; wr < 2; wr++) {
            u16 seq = push_uop(cpu, UOP_PTEST, wr ? 1 : 0);
            push_pf_tail_no_write(cpu);
            for (u32 r = 0; r < 8; r++) opcode_seq[(wr ? 0xF548u : 0xF568u) | r] = seq;
        }
    }

    if constexpr (cpukind == M68K_M68040) {
        // FSAVE (An)+ / -(An): 14 word writes, IDLE frame image ascending from the frame base.
        for (u32 pd = 0; pd < 2; pd++) {
            u16 setup = push_uop(cpu, UOP_FSAVE_SETUP, static_cast<u8>(pd));
            for (u8 w = 0; w < 14; w++) {
                const u8 sel = (w == 0) ? 1u : (w == 12) ? 2u : 0u;
                push_uop(cpu, UOP_FSAVE_WW, w, sel);
                push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
            }
            push_uop(cpu, UOP_PF0); push_pf_tail_no_write(cpu);
            // NULL-frame variant (fpu_just_reset): single zero longword + the same refill.
            u16 null_chain = static_cast<u16>(cpu.uop_pool_top);
            for (u8 w = 0; w < 2; w++) {
                push_uop(cpu, UOP_FSAVE_WW, w, 0);
                push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
            }
            push_uop(cpu, UOP_PF0); push_pf_tail_no_write(cpu);
            uop_pool[setup].c = static_cast<u8>(null_chain - setup - 1);
            for (u32 r = 0; r < 8; r++) opcode_seq[(pd ? 0xF320u : 0xF318u) | r] = setup;
        }

        // FRESTORE (An) f340+An / (An)+ f358+An -- read the frame longword, apply.
        for (u32 pi = 0; pi < 2; pi++) {
            u16 seq = push_uop(cpu, UOP_FRESTORE_SETUP, static_cast<u8>(pi));
            push_uop(cpu, UOP_RD_AT, 4, 0, 0);
            push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_HI);
            push_uop(cpu, UOP_RD_LO, 0);
            push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_LO);
            push_uop(cpu, UOP_FRESTORE_APPLY, static_cast<u8>(pi));
            push_pf_tail_no_write(cpu);
            for (u32 r = 0; r < 8; r++) opcode_seq[(pi ? 0xF358u : 0xF350u) | r] = seq;
        }
    }

}
