SH2ins(AND) {
    RN &= RM;
    PCinc;
}

SH2ins(ANDI) {
    R(0) &= IMM;
    PCinc;
}

SH2ins(ANDM) {
    u32 r = READ8(R(0) + cpu->regs.GBR) & IMM & 0xFF;
    WRITE8(R(0) + cpu->regs.GBR, r);
    PCinc;
}

SH2ins(NOT) {
    RN = ~RM;
    PCinc;
}

SH2ins(OR) {
    RN |= RM;
    PCinc;
}

SH2ins(ORI) {
    R(0) |= IMM;
    PCinc;
}

SH2ins(ORM) {
    u32 addr = cpu->regs.GBR + R(0);
    WRITE8(addr, READ8(addr) | IMM);
    PCinc;
}

SH2ins(TAS) {
    u32 val = READ8(RN);
    cpu->regs.SR.T = val == 0;
    val |= 0x80;
    WRITE8(RN, val);
    PCinc;
}

SH2ins(TST) {
    cpu->regs.SR.T = (RN & RM) == 0;
    PCinc;
}

SH2ins(TSTI) {
    cpu->regs.SR.T = (R(0) & IMM) == 0;
    PCinc;
}

SH2ins(TSTM) {
    cpu->regs.SR.T = (READ8(R(0) + cpu->regs.GBR) & IMM) == 0;
    PCinc;
}

SH2ins(XOR) {
    RN ^= RM;
    PCinc;
}

SH2ins(XORI) {
    R(0) ^= IMM;
    PCinc;
}

SH2ins(XORM) {
    u32 tmp = READ8(R(0) + cpu->regs.GBR) ^ IMM;
    WRITE8(R(0) + cpu->regs.GBR, tmp);
    PCinc;
}

SH2ins(ROTCL) {
    u32 v = RN >> 31;
    assert(cpu->regs.SR.T < 2);
    RN = (RN << 1) | cpu->regs.SR.T;
    cpu->regs.SR.T = v;
    PCinc;
}

SH2ins(ROTCR) {
    u32 tmp = RN & 1;
    assert(cpu->regs.SR.T < 2);
    RN = (RN >> 1) | (cpu->regs.SR.T << 31);
    cpu->regs.SR.T = tmp;
    PCinc;
}

SH2ins(ROTL) {
    cpu->regs.SR.T = RN >> 31;
    RN <<= 1;
    RN |= cpu->regs.SR.T;
    PCinc;
}

SH2ins(ROTR) {
    cpu->regs.SR.T = RN & 1;
    RN = (RN >> 1) | (cpu->regs.SR.T << 31);
    PCinc;
}

SH2ins(SHAL) {
    cpu->regs.SR.T = RN >> 31;
    RN <<= 1;
    PCinc;
}

SH2ins(SHAR) {
    cpu->regs.SR.T = RN & 1;
    RN = (RN >> 1) | (RN & 0x80000000);
    PCinc;
}

SH2ins(SHLL) {
    cpu->regs.SR.T = (RN >> 31) & 1;
    RN <<= 1;
    PCinc;
}

SH2ins(SHLL2) {
    RN <<= 2;
    PCinc;
}

SH2ins(SHLL8) {
    RN <<= 8;
    PCinc;
}

SH2ins(SHLL16) {
    RN <<= 16;
    PCinc;
}

SH2ins(SHLR) {
    cpu->regs.SR.T = RN & 1;
    RN >>= 1;
    PCinc;
}

SH2ins(SHLR2) {
    RN >>= 2;
    PCinc;
}

SH2ins(SHLR8) {
    RN >>= 8;
    PCinc;
}

SH2ins(SHLR16) {
    RN >>= 16;
    PCinc;
}
