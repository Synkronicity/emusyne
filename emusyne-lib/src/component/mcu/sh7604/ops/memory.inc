SH2ins(EMPTY) {
    printf("\nUNKNOWN OPCODE EXECUTION ATTEMPTED: %08x %04x", cpu->regs.PC, ins->opcode);
    dbg_break("BAD OPCODE", 0);
    fflush(stdout);
    PCinc;
}

SH2ins(MOV) {
    RN = RM;
    PCinc;
}

SH2ins(MOVI) {
    RN = sign_extend<8>(IMM);
    PCinc;
}

#define PCREL_BASE (cpu->in_delay_slot ? cpu->delay_pc + 2 : rPC + 4)

SH2ins(MOVA) {
    cpu->regs.R[0] = (PCREL_BASE & 0xFFFFFFFC) + (DISP * 4);
    PCinc;
}

SH2ins(MOVWI) {
    u32 addr = PCREL_BASE + (DISP * 2);
    RN = sign_extend<16>(READ16(addr));
    PCinc;
}

SH2ins(MOVLI) {
    u32 addr = (PCREL_BASE & 0xFFFFFFFC) + (DISP * 4);
    RN = READ32(addr);
    PCinc;
}

SH2ins(MOVBL) {
    RN = sign_extend<8>(READ8(RM));
    PCinc;
}

SH2ins(MOVWL) {
    RN = sign_extend<16>(READ16(RM));
    PCinc;
}

SH2ins(MOVLL) {
    RN = READ32(RM);
    PCinc;
}

SH2ins(MOVBS) {
    WRITE8(RN, RM);
    PCinc;
}

SH2ins(MOVWS) {
    WRITE16(RN, RM);
    PCinc;
}

SH2ins(MOVLS) {
    WRITE32(RN, RM);
    PCinc;
}

SH2ins(MOVBP) {
    RN = sign_extend<8>(READ8(RM));
    if (ins->Rn != ins->Rm)
        RM += 1;
    PCinc;
}

SH2ins(MOVWP) {
    RN = sign_extend<16>(READ16(RM));
    if (ins->Rn != ins->Rm)
        RM += 2;
    PCinc;
}

SH2ins(MOVLP) {
    RN = READ32(RM);
    if (ins->Rn != ins->Rm)
        RM += 4;
    PCinc;
}

SH2ins(MOVBM) {
    WRITE8(RN - 1, RM);
    RN -= 1;
    PCinc;
}

SH2ins(MOVWM) {
    WRITE16(RN - 2, RM);
    RN -= 2;
    PCinc;
}

SH2ins(MOVLM) {
    WRITE32(RN - 4, RM);
    RN -= 4;
    PCinc;
}

SH2ins(MOVBL4) {
    R(0) = sign_extend<8>(READ8(RM + DISP));
    PCinc;
}

SH2ins(MOVWL4) {
    R(0) = sign_extend<16>(READ16(RM + (DISP * 2)));
    PCinc;
}

SH2ins(MOVLL4) {
    RN = READ32(RM + (DISP * 4));
    PCinc;
}

SH2ins(MOVBS4) {
    WRITE8(RN + DISP, R(0));
    PCinc;
}

SH2ins(MOVWS4) {
    WRITE16(RN + (DISP * 2), R(0));
    PCinc;
}

SH2ins(MOVLS4) {
    WRITE32(RN + (DISP << 2), RM);
    PCinc;
}

SH2ins(MOVBL0) {
    RN = sign_extend<8>(READ8(R(0) + RM));
    PCinc;
}

SH2ins(MOVWL0) {
    RN = sign_extend<16>(READ16(RM + R(0)));
    PCinc;
}

SH2ins(MOVLL0) {
    RN = READ32(R(0) + RM);
    PCinc;
}

SH2ins(MOVBS0) {
    WRITE8(R(0) + RN, RM);
    PCinc;
}

SH2ins(MOVWS0) {
    WRITE16(R(0) + RN, RM);
    PCinc;
}

SH2ins(MOVLS0) {
    WRITE32(R(0) + RN, RM);
    PCinc;
}

SH2ins(MOVBLG) {
    R(0) = sign_extend<8>(READ8(DISP + cpu->regs.GBR));
    PCinc;
}

SH2ins(MOVWLG) {
    R(0) = sign_extend<16>(READ16((DISP * 2) + cpu->regs.GBR));
    PCinc;
}

SH2ins(MOVLLG) {
    R(0) = READ32((DISP * 4) + cpu->regs.GBR);
    PCinc;
}

SH2ins(MOVBSG) {
    WRITE8(DISP + cpu->regs.GBR, R(0));
    PCinc;
}

SH2ins(MOVWSG) {
    WRITE16((DISP << 1) + cpu->regs.GBR, R(0));
    PCinc;
}

SH2ins(MOVLSG) {
    WRITE32((DISP << 2) + cpu->regs.GBR, R(0));
    PCinc;
}

SH2ins(MOVT) {
    RN = cpu->regs.SR.T;
    PCinc;
}

SH2ins(SWAPB) {
    u32 tmp = RM;
    RN = tmp & 0xFFFF0000;
    RN |= (tmp >> 8) & 0xFF;
    RN |= (tmp << 8) & 0xFF00;
    PCinc;
}

SH2ins(SWAPW) {
    RN = ((RM & 0xFFFF0000) >> 16) | ((RM & 0xFFFF) << 16);
    PCinc;
}

SH2ins(XTRCT) {
    RN = ((RM << 16) & 0xFFFF0000) | ((RN >> 16) & 0x0000FFFF);
    PCinc;
}
