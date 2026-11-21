SH4ins(AND) {
    RN &= RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(ANDI) {
    R(0) &= IMM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(ANDM) {
    u32 result = READ8(R(0) + cpu->regs.GBR) & IMM & 0xFF;
    WRITE8(R(0) + cpu->regs.GBR, result);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(NOT) {
    RN = ~RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(OR) {
    RN |= RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(ORI) {
    R(0) |= IMM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(ORM) {
    u32 addr = cpu->regs.GBR + R(0);
    WRITE8(addr, READ8(addr) | IMM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(TAS) {
    u32 val = READ8(RN);
    cpu->regs.SR.T = val == 0;
    val |= 0x80;
    WRITE8(RN, val);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(TST) {
    cpu->regs.SR.T = (RN & RM) == 0;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(TSTI) {
    cpu->regs.SR.T = (R(0) & IMM) == 0;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(TSTM) {
    u32 tmp = READ8(R(0) + cpu->regs.GBR);
    cpu->regs.SR.T = (tmp & IMM) == 0;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(XOR) {
    RN ^= RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(XORI) {
    R(0) ^= IMM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(XORM) {
    u32 tmp = READ8(R(0) + cpu->regs.GBR) ^ IMM;
    WRITE8(R(0) + cpu->regs.GBR, tmp);
    PCinc;
    DISPATCH_NEXT;
}
