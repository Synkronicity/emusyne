SH2ins(BF) {
    i32 disp = static_cast<i32>(sign_extend<8>(DISP));
    if (cpu->regs.SR.T == 0) {
        rPC += 4 + (disp << 1);
        cpu->waitstates += 2; // taken: 3 states total
    } else
        rPC += 2;
}

SH2ins(BFS) {
    i32 disp = static_cast<i32>(sign_extend<8>(DISP));
    u32 temp = rPC;
    bool taken = (fT == 0);
    temp += taken ? (4 + (disp << 1)) : 4;
    DELAY_SLOT(temp);
    rPC = temp;
    if (taken) cpu->waitstates += 1; // taken: 2 states total
}

SH2ins(BT) {
    i32 disp = static_cast<i32>(sign_extend<8>(DISP));
    if (fT == 1) {
        rPC += 4 + (disp << 1);
        cpu->waitstates += 2; // taken: 3 states total
    } else
        rPC += 2;
}

SH2ins(BTS) {
    i32 disp = static_cast<i32>(sign_extend<8>(DISP));
    u32 temp = rPC;
    bool taken = (fT == 1);
    temp += taken ? (4 + (disp << 1)) : 4;
    DELAY_SLOT(temp);
    rPC = temp;
    if (taken) cpu->waitstates += 1; // taken: 2 states total
}

SH2ins(BRA) {
    i32 disp = static_cast<i32>(sign_extend<12>(DISP));
    u32 temp = rPC;
    temp += 4 + (disp << 1);
    DELAY_SLOT(temp);
    rPC = temp;
}

SH2ins(BRAF) {
    u32 val = rPC + 4 + RM;
    DELAY_SLOT(val);
    rPC = val;
}

SH2ins(BSR) {
    i32 disp = static_cast<i32>(sign_extend<12>(DISP));
    u32 temp = rPC;
    cpu->regs.PR = rPC + 4;
    temp += 4 + (disp << 1);
    DELAY_SLOT(temp);
    rPC = temp;
}

SH2ins(BSRF) {
    cpu->regs.PR = rPC + 4;
    u32 val = RM + rPC + 4;
    DELAY_SLOT(val);
    rPC = val;
}

SH2ins(JMP) {
    u32 val = RM;
    DELAY_SLOT(val);
    rPC = val;
}

SH2ins(JSR) {
    cpu->regs.PR = rPC + 4;
    u32 val = RM;
    DELAY_SLOT(val);
    rPC = val;
}

SH2ins(RTS) {
    u32 val = cpu->regs.PR;
    DELAY_SLOT(val);
    rPC = val;
}
