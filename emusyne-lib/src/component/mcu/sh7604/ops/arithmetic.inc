SH2ins(ADD) {
    RN += RM;
    PCinc;
}

SH2ins(ADDI) {
    RN += sign_extend<8>(IMM);
    PCinc;
}

SH2ins(ADDC) {
    u32 tmp1 = RN + RM;
    u32 tmp0 = RN;
    RN = tmp1 + cpu->regs.SR.T;
    cpu->regs.SR.T = tmp0 > tmp1;
    if (tmp1 > RN)
        cpu->regs.SR.T = 1;
    PCinc;
}

SH2ins(ADDV) {
    i64 br = static_cast<i64>(static_cast<i32>(RN)) + static_cast<i64>(static_cast<i32>(RM));
    cpu->regs.SR.T = (br >= 0x80000000) || (br < static_cast<i64>(0xFFFFFFFF80000000));
    RN += RM;
    PCinc;
}

SH2ins(CMPIM) {
    cpu->regs.SR.T = R(0) == sign_extend<8>(IMM);
    PCinc;
}

SH2ins(CMPEQ) {
    cpu->regs.SR.T = RN == RM;
    PCinc;
}

SH2ins(CMPHS) {
    cpu->regs.SR.T = RN >= RM;
    PCinc;
}

SH2ins(CMPGE) {
    cpu->regs.SR.T = static_cast<i32>(RN) >= static_cast<i32>(RM);
    PCinc;
}

SH2ins(CMPHI) {
    cpu->regs.SR.T = RN > RM;
    PCinc;
}

SH2ins(CMPGT) {
    cpu->regs.SR.T = static_cast<i32>(RN) > static_cast<i32>(RM);
    PCinc;
}

SH2ins(CMPPL) {
    cpu->regs.SR.T = static_cast<i32>(RN) > 0;
    PCinc;
}

SH2ins(CMPPZ) {
    cpu->regs.SR.T = static_cast<i32>(RN) >= 0;
    PCinc;
}

SH2ins(CMPSTR) {
    u32 r = RN ^ RM;
    cpu->regs.SR.T = (!(r & 0xFF000000)) || (!(r & 0xFF0000)) || (!(r & 0xFF00)) || (!(r & 0xFF));
    PCinc;
}

SH2ins(DIV0S) {
    cpu->regs.SR.Q = (RN & 0x80000000) != 0;
    cpu->regs.SR.M = (RM & 0x80000000) != 0;
    cpu->regs.SR.T = cpu->regs.SR.M != cpu->regs.SR.Q;
    PCinc;
}

SH2ins(DIV0U) {
    cpu->regs.SR.M = cpu->regs.SR.Q = cpu->regs.SR.T = 0;
    PCinc;
}

SH2ins(DIV1) {
    u8 old_q = static_cast<u8>(fQ);
    fQ = (RN & 0x80000000) != 0;
    u32 tmp2 = RM;
    RN <<= 1;
    RN |= fT;

    if (old_q == 0) {
        if (fM == 0) {
            u32 tmp0 = RN;
            RN -= tmp2;
            u8 tmp1 = static_cast<u8>(RN > tmp0);
            if (fQ == 0) fQ = tmp1;
            else fQ = tmp1 == 0;
        } else {
            u32 tmp0 = RN;
            RN += tmp2;
            u8 tmp1 = static_cast<u8>(RN < tmp0);
            if (fQ == 0) fQ = tmp1 == 0;
            else fQ = tmp1;
        }
    } else {
        if (fM == 0) {
            u32 tmp0 = RN;
            RN += tmp2;
            u8 tmp1 = static_cast<u8>(RN < tmp0);
            if (fQ == 0) fQ = tmp1;
            else fQ = tmp1 == 0;
        } else {
            u32 tmp0 = RN;
            RN -= tmp2;
            u8 tmp1 = static_cast<u8>(RN > tmp0);
            if (fQ == 0) fQ = tmp1 == 0;
            else fQ = tmp1;
        }
    }
    fT = (fQ == fM);
    PCinc;
}

SH2ins(DMULS) {
    const i64 rn = static_cast<i64>(static_cast<i32>(RN));
    const i64 rm = static_cast<i64>(static_cast<i32>(RM));
    const i64 r = rn * rm;
    cpu->regs.MACH = static_cast<u32>(r >> 32);
    cpu->regs.MACL = static_cast<u32>(r & 0xFFFFFFFF);
    PCinc;
}

SH2ins(DMULU) {
    u64 n = RN;
    u64 m = RM;
    u64 r = n * m;
    cpu->regs.MACH = static_cast<u32>((r >> 32) & 0xFFFFFFFF);
    cpu->regs.MACL = static_cast<u32>(r & 0xFFFFFFFF);
    PCinc;
}

SH2ins(DT) {
    RN--;
    cpu->regs.SR.T = RN == 0;
    PCinc;
}

SH2ins(EXTSB) {
    RN = sign_extend<8>(RM & 0xFF);
    PCinc;
}

SH2ins(EXTSW) {
    RN = sign_extend<16>(RM & 0xFFFF);
    PCinc;
}

SH2ins(EXTUB) {
    RN = RM & 0xFF;
    PCinc;
}

SH2ins(EXTUW) {
    RN = RM & 0xFFFF;
    PCinc;
}

SH2ins(MACL) {
    // SH-2 hardware, Rm==Rn: the second read lands at the post-incremented address,
    // not a duplicate of the first.
    i64 rn = static_cast<i64>(static_cast<i32>(READ32(RN)));
    RN += 4;
    i64 rm = static_cast<i64>(static_cast<i32>(READ32(RM)));
    RM += 4;
    i64 product = rn * rm;
    i64 r = ((static_cast<i64>(static_cast<i32>(cpu->regs.MACH)) << 32)
             | static_cast<i64>(static_cast<u32>(cpu->regs.MACL))) + product;
    if (cpu->regs.SR.S) {
        static constexpr i64 MAX48 = (1LL << 47) - 1;
        static constexpr i64 MIN48 = -(1LL << 47);
        if (r > MAX48) r = MAX48;
        else if (r < MIN48) r = MIN48;
    }
    cpu->regs.MACH = static_cast<u32>(r >> 32);
    cpu->regs.MACL = static_cast<u32>(r & 0xFFFFFFFF);
    PCinc;
}

SH2ins(MACW) {
    i64 rn = static_cast<i64>(static_cast<i16>(READ16(RN)));
    RN += 2;
    i64 rm = static_cast<i64>(static_cast<i16>(READ16(RM)));
    RM += 2;
    i64 product = rn * rm;
    if (cpu->regs.SR.S) {
        i64 sum = static_cast<i64>(static_cast<i32>(cpu->regs.MACL)) + product;
        if (sum > 0x7FFFFFFFLL) { cpu->regs.MACL = 0x7FFFFFFFu; cpu->regs.MACH |= 1; }
        else if (sum < -0x80000000LL) { cpu->regs.MACL = 0x80000000u; cpu->regs.MACH |= 1; }
        else cpu->regs.MACL = static_cast<u32>(static_cast<i32>(sum));
    } else {
        u64 umac = (static_cast<u64>(cpu->regs.MACH) << 32) | static_cast<u32>(cpu->regs.MACL);
        u64 ur = umac + static_cast<u64>(product);
        cpu->regs.MACH = static_cast<u32>(ur >> 32);
        cpu->regs.MACL = static_cast<u32>(ur & 0xFFFFFFFF);
    }
    PCinc;
}

SH2ins(MULL) {
    rMACL = RN * RM;
    PCinc;
}

SH2ins(MULS) {
    cpu->regs.MACL = static_cast<u32>(static_cast<i32>(static_cast<i16>(RN)) * static_cast<i32>(static_cast<i16>(RM)));
    PCinc;
}

SH2ins(MULU) {
    cpu->regs.MACL = (RN & 0xFFFF) * (RM & 0xFFFF);
    PCinc;
}

SH2ins(NEG) {
    RN = static_cast<u32>(0 - static_cast<i32>(RM));
    PCinc;
}

SH2ins(NEGC) {
    u32 temp = 0 - RM;
    RN = temp - cpu->regs.SR.T;
    if (0 < temp)
        cpu->regs.SR.T = 1;
    else
        cpu->regs.SR.T = 0;
    if (temp < RN)
        cpu->regs.SR.T = 1;
    PCinc;
}

SH2ins(SUB) {
    RN -= RM;
    PCinc;
}

SH2ins(SUBC) {
    u32 tmp1 = RN - RM;
    u32 tmp0 = RN;
    RN = tmp1 - cpu->regs.SR.T;
    cpu->regs.SR.T = tmp0 < tmp1;
    if (tmp1 < RN)
        cpu->regs.SR.T = 1;
    PCinc;
}

SH2ins(SUBV) {
    i64 br = static_cast<i64>(static_cast<i32>(RN)) - static_cast<i64>(static_cast<i32>(RM));
    cpu->regs.SR.T = (br >= 0x80000000) || (br < static_cast<i64>(0xFFFFFFFF80000000));
    RN -= RM;
    PCinc;
}
