template<M68x_kinds cpukind>
void core<cpukind>::build_exception_sequences()
{
    core<cpukind> &cpu = *this;
    auto push_exc_vector_tail = [&cpu]() {
        push_uop(cpu, UOP_EXC_VEC_RD); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_HI);
        push_uop(cpu, UOP_RD_LO, 0); push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RD3_LO);
        push_uop(cpu, UOP_EXC_SETPC_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT);
        push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_DONE);
    };
    auto push_exc_frame_word = [&cpu](u8 offset, u8 sel) {
        push_uop(cpu, UOP_EXC_WR, offset, sel);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
    };
    auto push_exc_frame_long = [&cpu](u8 offset, u8 sel) {
        push_uop(cpu, UOP_EXC_WR_L, offset, sel);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
        push_uop(cpu, UOP_EXC_WR_L2, offset, sel);
        push_uop(cpu, UOP_WR1); push_uop(cpu, UOP_WR2); push_uop(cpu, UOP_WR3);
    };

    {
        // 68010+ frame gains a format/vector word above PC_LO: SP+0=SR, SP+2=PC_HI,
        // SP+4=PC_LO, SP+6=FORMAT.
        SEQ_EXC_G12 = push_uop(cpu, UOP_WAIT_DYN);
        if constexpr (cpukind >= M68K_M68010) {
            push_exc_frame_word(0, EV_SR);
            push_exc_frame_word(2, EV_PC_HI);
            push_exc_frame_word(4, EV_PC_LO);
            push_exc_frame_word(6, EV_FORMAT);
        } else {
            push_exc_frame_word(4, EV_PC_LO);
            push_exc_frame_word(0, EV_SR);
            push_exc_frame_word(2, EV_PC_HI);
        }
        push_exc_vector_tail();

        // 68020+ format-2 group1/2 frame: SP+0=SR, SP+2=PC_HI, SP+4=PC_LO, SP+6=FORMAT,
        // SP+8=instruction PC high, SP+10=instruction PC low. The observed bus order writes the
        // extension longword first, then format, PC, and SR.
        // 68040 access fault: format $7, 30 words.
        SEQ_EXC_AF = push_uop(cpu, UOP_WAIT_DYN);
        push_exc_frame_word(0, EV_SR);
        push_exc_frame_word(2, EV_PC_HI);
        push_exc_frame_word(4, EV_PC_LO);
        push_exc_frame_word(6, EV_FORMAT);
        push_exc_frame_word(8, EV_ADDR_HI);
        push_exc_frame_word(10, EV_ADDR_LO);
        push_exc_frame_word(12, EV_SSW);
        push_exc_frame_word(14, EV_ZERO); // WB3S
        push_exc_frame_word(16, EV_ZERO); // WB2S
        push_exc_frame_word(18, EV_ZERO); // WB1S
        push_exc_frame_word(20, EV_FA_HI);
        push_exc_frame_word(22, EV_FA_LO);
        for (u8 zoff = 24; zoff < 60; zoff += 2) push_exc_frame_word(zoff, EV_ZERO);
        push_exc_vector_tail();

        SEQ_EXC_G12F2 = push_uop(cpu, UOP_WAIT_DYN);
        push_exc_frame_word(8, EV_ADDR_HI);
        push_exc_frame_word(10, EV_ADDR_LO);
        push_exc_frame_word(6, EV_FORMAT);
        push_exc_frame_word(2, EV_PC_HI);
        push_exc_frame_word(4, EV_PC_LO);
        push_exc_frame_word(0, EV_SR);
        push_exc_vector_tail();
    }

    {
        SEQ_FAULT = push_uop(cpu, UOP_FAULT_AS);
        push_uop(cpu, UOP_FAULT_T2); push_uop(cpu, UOP_FAULT_T3);
        push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT);
        push_uop(cpu, UOP_G0_FRAME);

        SEQ_FAULT_PRE = push_uop(cpu, UOP_WAIT_DYN);
        push_uop(cpu, UOP_FAULT_T0);
        push_uop(cpu, UOP_FAULT_AS);
        push_uop(cpu, UOP_FAULT_T2); push_uop(cpu, UOP_FAULT_T3);
        push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT);
        push_uop(cpu, UOP_G0_FRAME);

        SEQ_EXC_G0 = push_uop(cpu, UOP_WAIT_DYN);
        if constexpr (cpukind == M68K_M68010) {
            // 68010 format-$8 group0 frame.
            push_exc_frame_word(0, EV_SR);
            push_exc_frame_word(2, EV_PC_HI);
            push_exc_frame_word(4, EV_PC_LO);
            push_exc_frame_word(6, EV_G0FMT); // 0x8008
            push_exc_frame_word(8, EV_ZERO); // SSW
            push_exc_frame_word(10, EV_ZERO); // FA hi
            push_exc_frame_word(12, EV_ZERO); // FA lo
            push_exc_frame_word(16, EV_ZERO); // DOB
            push_exc_frame_word(20, EV_ZERO); // DIB
            push_exc_frame_word(24, EV_ZERO); // IIB
            push_exc_vector_tail();
        } else if constexpr (cpukind >= M68K_M68020) {
            // 68020/040 format-$B group0 frame, 46 words.
            push_exc_frame_word(0, EV_SR);
            push_exc_frame_long(2, 1); // PC (32-bit)
            push_exc_frame_word(6, EV_G0FMT); // 0xB008
            push_exc_frame_word(8, EV_ZERO);
            push_exc_frame_word(10, EV_G0SSW020); // 0x0100
            push_exc_frame_word(12, EV_ZERO);
            push_exc_frame_word(14, EV_ZERO);
            push_exc_frame_long(16, 0); // fault address
            push_exc_frame_word(20, EV_ZERO);
            push_exc_frame_word(22, EV_ZERO);
            push_exc_frame_long(24, 0);
            push_exc_frame_long(28, 0);
            push_exc_frame_long(32, 0);
            push_exc_frame_long(36, 0);
            push_exc_frame_long(40, 0);
            push_exc_frame_long(44, 0);
            push_exc_frame_word(48, EV_ZERO); // INTERNAL 3 words
            push_exc_frame_long(50, 0);
            push_exc_frame_word(54, EV_ZERO);
            push_exc_frame_long(56, 0);
            push_exc_frame_long(60, 0);
            push_exc_frame_long(64, 0);
            push_exc_frame_long(68, 0);
            push_exc_frame_long(72, 0);
            push_exc_frame_long(76, 0);
            push_exc_frame_long(80, 0);
            push_exc_frame_long(84, 0);
            push_exc_frame_long(88, 0);
            push_exc_vector_tail();
        } else {
            push_exc_frame_word(12, EV_PC_LO);
            push_exc_frame_word(8, EV_SR);
            push_exc_frame_word(10, EV_PC_HI);
            push_exc_frame_word(6, EV_IR);
            push_exc_frame_word(4, EV_ADDR_LO);
            push_exc_frame_word(0, EV_FIRST);
            push_exc_frame_word(2, EV_ADDR_HI);
            push_exc_vector_tail();
        }
    }

    {
        // 68010+ format/vector word, only known once IACK completes: pushed alongside PC_LO/PC_HI
        // post-IACK, not alongside SR pre-IACK. SP+0=SR, SP+2=PC_HI, SP+4=PC_LO, SP+6=FORMAT.
        SEQ_IRQ = push_uop(cpu, UOP_WAIT_DYN);
        push_exc_frame_word(0, EV_SR);
        push_uop(cpu, UOP_IAQ0); push_uop(cpu, UOP_IAQ1); push_uop(cpu, UOP_IAQ2); push_uop(cpu, UOP_IAQ3);
        push_uop(cpu, UOP_IACK);
        push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT);
        if constexpr (cpukind >= M68K_M68010) {
            push_exc_frame_word(4, EV_PC_LO);
            push_exc_frame_word(2, EV_PC_HI);
            push_exc_frame_word(6, EV_FORMAT);
        } else {
            push_exc_frame_word(4, EV_PC_LO);
            push_exc_frame_word(2, EV_PC_HI);
        }
        push_exc_vector_tail();
    }

    {
        SEQ_RESET = push_uop(cpu, UOP_RST_RD, 0);
        push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RST_RD3, 0);
        for (u8 step = 1; step < 6; step++) {
            push_uop(cpu, UOP_RST_RD, step);
            push_uop(cpu, UOP_RD1); push_uop(cpu, UOP_RD2); push_uop(cpu, UOP_RST_RD3, step);
        }
    }

    SEQ_STOPPED = push_uop(cpu, UOP_STOPPED);

    // Double bus fault: real hardware halts.
    SEQ_DOUBLE_FAULT_HALT = push_uop(cpu, UOP_PF1);
    push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
    push_uop(cpu, UOP_PF0); push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2);
    push_uop(cpu, UOP_PF3_DONE_HALT);

}
