SH4ins(ADD) {
    RN += RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(ADDI) {
    u32 val = IMM;
    RN += sign_extend<8>(val);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(ADDC) {
    u32 tmp1 = RN + RM;
    u32 tmp0 = RN;
    RN = tmp1 + cpu->regs.SR.T;

    cpu->regs.SR.T = tmp0 > tmp1;

    if (tmp1 > RN) cpu->regs.SR.T = 1;

    PCinc;
    DISPATCH_NEXT;
}

SH4ins(ADDV) {
    // Thanks Reicast!
    i64 wide_sum = static_cast<i64>(static_cast<i32>(RN)) + static_cast<i64>(static_cast<i32>(RM));

    cpu->regs.SR.T = (wide_sum >= 0x80000000) || (wide_sum < static_cast<i64>(0xFFFFFFFF80000000u));

    RN += RM;

    PCinc;
    DISPATCH_NEXT;
}

SH4ins(CMPIM) {
    cpu->regs.SR.T = R(0) == sign_extend<8>(IMM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(CMPEQ) {
    cpu->regs.SR.T = RN == RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(CMPHS) {
    cpu->regs.SR.T = RN >= RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(CMPGE) {
    cpu->regs.SR.T = (static_cast<i32>(RN) >= static_cast<i32>(RM));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(CMPHI) {
    cpu->regs.SR.T = RN > RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(CMPGT) {
    cpu->regs.SR.T = static_cast<i32>(RN) > static_cast<i32>(RM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(CMPPL) {
    cpu->regs.SR.T = static_cast<i32>(RN) > 0;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(CMPPZ) {
    cpu->regs.SR.T = static_cast<i32>(RN) >= 0;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(CMPSTR) {
    u32 differing_bits = RN ^ RM;
    cpu->regs.SR.T = (!(differing_bits & 0xFF000000)) || (!(differing_bits & 0xFF0000)) || (!(differing_bits & 0xFF00)) || (!(differing_bits & 0xFF));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(DIV0S) {
    cpu->regs.SR.Q = (RN & 0x80000000) != 0;

    cpu->regs.SR.M = (RM & 0x80000000) != 0;

    cpu->regs.SR.T = cpu->regs.SR.M != cpu->regs.SR.Q;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(DIV0U) {
    cpu->regs.SR.M = cpu->regs.SR.Q = cpu->regs.SR.T = 0;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(DIV1) {
    unsigned long tmp0;
    u8 tmp1;

    u8 old_q = fQ;
    fQ = (0x80000000 & RN) != 0;
    unsigned long tmp2 = RM;
    RN <<= 1;
    RN |= fT;

    if (old_q == 0) {
        if (fM == 0) {
            tmp0 = RN;
            RN -= tmp2;
            tmp1 = RN > tmp0;

            if (fQ == 0) fQ = tmp1;
            else if (fQ == 1) fQ = tmp1 == 0;
        } else if (fM == 1) {
            tmp0 = RN;
            RN += tmp2;
            tmp1 = RN < tmp0;

            if (fQ == 0) fQ = tmp1 == 0;
            else if (fQ == 1) fQ = tmp1;
        }
    } else if (old_q == 1) {
        if (fM == 0) {
            tmp0 = RN;
            RN += tmp2;
            tmp1 = RN < tmp0;

            if (fQ == 0) fQ = tmp1;
            else if (fQ == 1) fQ = tmp1 == 0;
        } else if (fM == 1) {
            tmp0 = RN;
            RN -= tmp2;
            tmp1 = RN > tmp0;

            if (fQ == 0) fQ = tmp1 == 0;
            else if (fQ == 1) fQ = tmp1;
        }
    }

    fT = (fQ == fM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(DMULS) {
    const i64 rn = static_cast<i64>(static_cast<i32>(RN));
    const i64 rm = static_cast<i64>(static_cast<i32>(RM));
    const i64 product = rn * rm;
    cpu->regs.MACH = static_cast<u32>(product >> 32);
    cpu->regs.MACL = static_cast<u32>(product & 0xFFFFFFFF);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(DMULU) {
    // TODO: this appears correct...but...maybe try weird sh4-instrs version?
    u64 n = RN;
    u64 m = RM;
    u64 product = n * m;
    cpu->regs.MACH = ((product >> 32) & 0xFFFFFFFF);
    cpu->regs.MACL = product & 0xFFFFFFFF;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(DT) {
    RN--;
    cpu->regs.SR.T = RN == 0;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(EXTSB) {
    RN = RM & 0xFF;
    RN = sign_extend<8>(RN);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(EXTSW) {
    RN = RM & 0xFFFF;
    RN = sign_extend<16>(RN);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(EXTUB) {
    RN = RM & 0xFF;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(EXTUW) {
    RN = RM & 0xFFFF;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MACL) {
    i64 rn = static_cast<i64>(static_cast<i32>(READ32(RN)));
    i64 rm = static_cast<i64>(static_cast<i32>(READ32(RM)));
    RM += 4;
    RN += 4;
    i64 mac = (static_cast<i64>(cpu->regs.MACH) << 32) | cpu->regs.MACL;
    i64 result = (rn * rm) + mac;
    cpu->regs.MACH = (result >> 32);
    cpu->regs.MACL = (result & 0xFFFFFFFF);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MACW) {
    i64 rn = static_cast<i64>(static_cast<i16>(READ16(RN)));
    i64 rm = static_cast<i64>(static_cast<i16>(READ16(RM)));
    RN += 2;
    RM += 2;
    i64 mac = (static_cast<i64>(cpu->regs.MACH) << 32) | cpu->regs.MACL;
    i64 result = (rn * rm) + mac;
    cpu->regs.MACH = static_cast<u32>(static_cast<i32>(result >> 32));
    cpu->regs.MACL = static_cast<u32>(static_cast<i32>(result & 0xFFFFFFFF));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MULL) {
    rMACL = RN * RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MULS) {
    cpu->regs.MACL = static_cast<u32>(static_cast<i32>(static_cast<i16>(RN)) * static_cast<i32>(static_cast<i16>(RM)));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MULU) {
    cpu->regs.MACL = (RN & 0xFFFF) * (RM & 0xFFFF);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(NEG) {
    RN = static_cast<u32>(0 - static_cast<i32>(RM));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(NEGC) {
    u32 temp = 0 - RM;
    RN = temp - cpu->regs.SR.T;

    if (0 < temp) cpu->regs.SR.T = 1;
    else cpu->regs.SR.T = 0;

    if (temp < RN) cpu->regs.SR.T = 1;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SUB) {
    RN -= RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SUBC) {
    u32 tmp1 = RN - RM;
    u32 tmp0 = RN;
    RN = tmp1 - cpu->regs.SR.T;

    cpu->regs.SR.T = tmp0 < tmp1;
    if (tmp1 < RN) cpu->regs.SR.T = 1;

    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SUBV) {
    i64 wide_difference = static_cast<i64>(static_cast<i32>(RN)) - static_cast<i64>(static_cast<i32>(RM));

    cpu->regs.SR.T = (wide_difference >= 0x80000000) || (wide_difference < static_cast<i64>(0xFFFFFFFF80000000u));
    RN -= RM;

    PCinc;
    DISPATCH_NEXT;
}
