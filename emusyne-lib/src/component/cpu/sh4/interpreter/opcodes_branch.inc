SH4ins(BF) {
    assert(cpu->regs.SR.T < 2);

    i32 disp = static_cast<i32>(sign_extend<8>(DISP));

    u32 branch_pc = CUR_PC;
    if (cpu->regs.SR.T == 0) rPC = branch_pc + 4 + (disp << 1);
    else rPC = branch_pc + 2;
    BST_COND(cpu->regs.SR.T == 0);
    DISPATCH_LINK;
}

SH4ins(BFS) {
    i32 disp = static_cast<i32>(sign_extend<8>(DISP));
    u32 target = CUR_PC;
    if (fT == 0) target += 4 + (disp << 1);
    else target += 4;

    DELAY_SLOT;

    rPC = target;
    BST_COND(cpu->regs.SR.T == 0);
    DISPATCH_LINK;
}

SH4ins(BT) {
    i32 disp = static_cast<i32>(sign_extend<8>(DISP));

    u32 branch_pc = CUR_PC;
    if (fT == 1) rPC = branch_pc + 4 + (disp << 1);
    else rPC = branch_pc + 2;
    BST_COND(cpu->regs.SR.T == 1);
    DISPATCH_LINK;
}

SH4ins(BTS) {
    i32 disp = static_cast<i32>(sign_extend<8>(DISP));
    u32 target = CUR_PC;

    if (fT == 1) target += 4 + (disp << 1);
    else target += 4;

    DELAY_SLOT;
    rPC = target;
    BST_COND(cpu->regs.SR.T == 1);
    DISPATCH_LINK;
}

SH4ins(BRA) {
    i32 disp = static_cast<i32>(sign_extend<12>(DISP));
    u32 target = CUR_PC;
    target += 4 + (disp << 1);
    DELAY_SLOT;
    rPC = target;
    BST_BRA();
    DISPATCH_LINK;
}

SH4ins(BRAF) {
    u32 target = CUR_PC + 4 + RM;
    DELAY_SLOT;
    rPC = target;
    BST_BRAF();
    DISPATCH_LINK;
}

SH4ins(BSR) {
    i32 disp = static_cast<i32>(sign_extend<12>(DISP));
    u32 target = CUR_PC;

    cpu->regs.PR = target + 4;
    target += 4 + (disp << 1);
    DELAY_SLOT;
    rPC = target;
    BST_BSR(cpu->regs.PR);
    DISPATCH_LINK;
}

SH4ins(BSRF) {
    u32 branch_pc = CUR_PC;
    cpu->regs.PR = branch_pc + 4;
    u32 target = RM + branch_pc + 4;
    DELAY_SLOT;
    rPC = target;
    BST_BSRF(cpu->regs.PR);
    DISPATCH_LINK;
}

SH4ins(JMP) {
    u32 target = RM;
    DELAY_SLOT;
    rPC = target;
    BST_JMP();
    DISPATCH_LINK;
}

SH4ins(JSR) {
    cpu->regs.PR = CUR_PC + 4;
    u32 target = RM;
    DELAY_SLOT;
    rPC = target;
    BST_JSR(cpu->regs.PR, rPC);
    DISPATCH_LINK;
}

SH4ins(RTS) {
    u32 target = cpu->regs.PR;
    DELAY_SLOT;
    rPC = target;
    BST_RTS(rPC);
    DISPATCH_LINK;
}
