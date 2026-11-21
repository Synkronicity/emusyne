SH4ins(ROTCL) {
    u32 v = (RN >> 31);
    assert(cpu->regs.SR.T < 2);
    RN = (RN << 1) | cpu->regs.SR.T;
    cpu->regs.SR.T = v;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(ROTCR) {
    u32 tmp = RN & 1;
    assert(cpu->regs.SR.T < 2);
    RN = (RN >> 1) | (cpu->regs.SR.T << 31);
    cpu->regs.SR.T = tmp;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(ROTL) {
    cpu->regs.SR.T = RN >> 31;
    RN <<= 1;
    RN |= cpu->regs.SR.T;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(ROTR) {
    cpu->regs.SR.T = RN & 1;
    RN = (RN >> 1) | (cpu->regs.SR.T << 31);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHAD) {
    u32 s = RM & 0x80000000;

    if (s == 0)
        RN <<= RM & 0x1F;
    else if ((RM & 0x1F) == 0)
    {
        //RN=(u32)(((i32)RN)>>31);
        if ((RN & 0x80000000) == 0)
            RN = 0;
        else
            RN = 0xFFFFFFFF;
    }
    else
        RN = static_cast<u32>(static_cast<i32>(RN) >> ((~RM & 0x1F) + 1));

    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHAL) {
    cpu->regs.SR.T = RN >> 31;
    RN <<= 1;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHAR) {
    cpu->regs.SR.T = RN & 1;
    RN = (RN >> 1) | (RN & 0x80000000);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHLD) {
    u32 sgn = RM & 0x80000000;

    if (sgn == 0)
        RN <<= (RM & 0x1F);
    else if ((RM & 0x1F) == 0)
        RN = 0;
    else
        RN = static_cast<u32>(RN) >> ((~RM & 0x1F) + 1);

    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHLL) {
    cpu->regs.SR.T = (RN >> 31) & 1;
    RN <<= 1;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHLL2) {
    RN <<= 2;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHLL8) {
    RN <<= 8;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHLL16) {
    RN <<= 16;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHLR) {
    cpu->regs.SR.T = RN & 1;
    RN >>= 1;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHLR2) {
    RN >>= 2;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHLR8) {
    RN >>= 8;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHLR16) {
    RN >>= 16;
    PCinc;
    DISPATCH_NEXT;
}
