SH2ins(CLRMAC) {
    cpu->regs.MACH = cpu->regs.MACL = 0;
    PCinc;
}

SH2ins(CLRT) {
    cpu->regs.SR.T = 0;
    PCinc;
}

SH2ins(LDCSR) {
    cpu->regs.SR_set(RM & 0x100003F3);
    cpu->update_irq_line();
    EXEC_NEXT_NO_INT;
}

SH2ins(LDCMSR) {
    u32 r = READ32(RM) & 0x100003F3;
    RM += 4;
    cpu->regs.SR_set(r);
    cpu->update_irq_line();
    EXEC_NEXT_NO_INT;
}

SH2ins(LDCGBR) {
    cpu->regs.GBR = RM;
    EXEC_NEXT_NO_INT;
}

SH2ins(LDCMGBR) {
    cpu->regs.GBR = READ32(RM);
    RM += 4;
    EXEC_NEXT_NO_INT;
}

SH2ins(LDCVBR) {
    cpu->regs.VBR = RM;
    EXEC_NEXT_NO_INT;
}

SH2ins(LDCMVBR) {
    cpu->regs.VBR = READ32(RM);
    RM += 4;
    EXEC_NEXT_NO_INT;
}

SH2ins(LDSMACH) {
    rMACH = RM;
    EXEC_NEXT_NO_INT;
}

SH2ins(LDSMMACH) {
    rMACH = READ32(RM);
    RM += 4;
    EXEC_NEXT_NO_INT;
}

SH2ins(LDSMACL) {
    rMACL = RM;
    EXEC_NEXT_NO_INT;
}

SH2ins(LDSMMACL) {
    cpu->regs.MACL = READ32(RM);
    RM += 4;
    EXEC_NEXT_NO_INT;
}

SH2ins(LDSPR) {
    cpu->regs.PR = RM;
    EXEC_NEXT_NO_INT;
}

SH2ins(LDSMPR) {
    cpu->regs.PR = READ32(RM);
    RM += 4;
    EXEC_NEXT_NO_INT;
}

SH2ins(NOP) {
    PCinc;
}

SH2ins(RTE) {
    u32 new_pc = READ32(cpu->regs.R[15]);
    cpu->regs.R[15] += 4;
    u32 new_sr = READ32(cpu->regs.R[15]);
    cpu->regs.R[15] += 4;
    DELAY_SLOT(new_pc);
    cpu->regs.SR_set(new_sr);
    cpu->update_irq_line();
    rPC = new_pc;
}

SH2ins(SETT) {
    cpu->regs.SR.T = 1;
    PCinc;
}

SH2ins(SLEEP) {
    PCinc;
}

SH2ins(STCSR) {
    RN = cpu->regs.SR_get();
    EXEC_NEXT_NO_INT;
}

SH2ins(STCMSR) {
    RN -= 4;
    WRITE32(RN, cpu->regs.SR_get());
    EXEC_NEXT_NO_INT;
}

SH2ins(STCGBR) {
    RN = cpu->regs.GBR;
    EXEC_NEXT_NO_INT;
}

SH2ins(STCMGBR) {
    RN -= 4;
    WRITE32(RN, cpu->regs.GBR);
    EXEC_NEXT_NO_INT;
}

SH2ins(STCVBR) {
    RN = cpu->regs.VBR;
    EXEC_NEXT_NO_INT;
}

SH2ins(STCMVBR) {
    RN -= 4;
    WRITE32(RN, cpu->regs.VBR);
    EXEC_NEXT_NO_INT;
}

SH2ins(STSMACH) {
    RN = cpu->regs.MACH;
    EXEC_NEXT_NO_INT;
}

SH2ins(STSMMACH) {
    RN -= 4;
    WRITE32(RN, cpu->regs.MACH);
    EXEC_NEXT_NO_INT;
}

SH2ins(STSMACL) {
    RN = rMACL;
    EXEC_NEXT_NO_INT;
}

SH2ins(STSMMACL) {
    RN -= 4;
    WRITE32(RN, cpu->regs.MACL);
    EXEC_NEXT_NO_INT;
}

SH2ins(STSPR) {
    RN = cpu->regs.PR;
    EXEC_NEXT_NO_INT;
}

SH2ins(STSMPR) {
    RN -= 4;
    WRITE32(RN, cpu->regs.PR);
    EXEC_NEXT_NO_INT;
}

SH2ins(TRAPA) {
    PCinc;
    cpu->regs.R[15] -= 4;
    WRITE32(cpu->regs.R[15], cpu->regs.SR_get());
    cpu->regs.R[15] -= 4;
    WRITE32(cpu->regs.R[15], rPC);
    rPC = READ32(cpu->regs.VBR + (IMM * 4));
}
