SH4ins(BF) {
    assert(cpu->regs.SR.T < 2);

    i32 disp = static_cast<i32>(sign_extend<8>(DISP));

    u32 cur = CUR_PC;
    if (cpu->regs.SR.T == 0)
        rPC = cur + 4 + (disp << 1);
    else
        rPC = cur + 2;
    BST_COND(cpu->regs.SR.T == 0);
    DISPATCH_LINK;
}

SH4ins(BFS) {
    i32 disp = static_cast<i32>(sign_extend<8>(DISP));
    u32 temp = CUR_PC;
    if (fT == 0)
        temp += 4 + (disp << 1);
    else
        temp += 4;

    DELAY_SLOT;

    rPC = temp;
    BST_COND(cpu->regs.SR.T == 0);
    DISPATCH_LINK;
}

SH4ins(BT) {
    i32 disp = static_cast<i32>(sign_extend<8>(DISP));

    u32 cur = CUR_PC;
    if (fT == 1)
        rPC = cur + 4 + (disp << 1);
    else
        rPC = cur + 2;
    BST_COND(cpu->regs.SR.T == 1);
    DISPATCH_LINK;
}

SH4ins(BTS) {
    i32 disp = static_cast<i32>(sign_extend<8>(DISP));
    u32 temp = CUR_PC;

    if (fT == 1)
        temp += 4 + (disp << 1);
    else
        temp += 4;

    DELAY_SLOT;
    rPC = temp;
    BST_COND(cpu->regs.SR.T == 1);
    DISPATCH_LINK;
}

SH4ins(BRA) {
    i32 disp = static_cast<i32>(sign_extend<12>(DISP));
    u32 temp = CUR_PC;
    temp += 4 + (disp << 1);
    DELAY_SLOT;
    rPC = temp;
    BST_BRA();
    DISPATCH_LINK;
}

SH4ins(BRAF) {
    u32 val = CUR_PC + 4 + RM;
    DELAY_SLOT;
    rPC = val;
    BST_BRAF();
    DISPATCH_LINK;
}

SH4ins(BSR) {
    i32 disp = static_cast<i32>(sign_extend<12>(DISP));
    u32 temp = CUR_PC;

    cpu->regs.PR = temp + 4;
    temp += 4 + (disp << 1);
    DELAY_SLOT;
    rPC = temp;
    BST_BSR(cpu->regs.PR);
    DISPATCH_LINK;
}

SH4ins(BSRF) {
    u32 cur = CUR_PC;
    cpu->regs.PR = cur + 4;
    u32 val = RM + cur + 4;
    DELAY_SLOT;
    rPC = val;
    BST_BSRF(cpu->regs.PR);
    DISPATCH_LINK;
}

SH4ins(JMP) {
    u32 val = RM;
    DELAY_SLOT;
    rPC = val;
    BST_JMP();
    DISPATCH_LINK;
}

SH4ins(JSR) {
    cpu->regs.PR = CUR_PC + 4;
    u32 val = RM;
    DELAY_SLOT;
    rPC = val;
    BST_JSR(cpu->regs.PR, rPC);
    DISPATCH_LINK;
}

SH4ins(RTS) {
    u32 val = cpu->regs.PR;
    DELAY_SLOT;
    rPC = val;
    BST_RTS(rPC);
    DISPATCH_LINK;
}
