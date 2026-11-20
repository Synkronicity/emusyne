// 68010+ ONLY

bind_opcode("0100 1110 0111 0100", 2, FAM_RTD, &disasm_RTD, 0, NULL, NULL, 0, OM_none);

for (u32 m = 0; m < 8; m++) {
    for (u32 r = 0; r < 8; r++) {
        if ((m == 1) || ((m == 7) && (r >= 2))) continue;
        op1 = mk_ea(m, r);
        bind_opcode("0100 0010 11.. ....", 2, FAM_MOVE_FROM_CCR, &disasm_MOVE_FROM_CCR, (m << 3) | r, &op1, NULL, 0, OM_ea);
    }
}

// MOVEC: variant 0 = Rc->Rn (read control reg), variant 1 = Rn->Rc (write control reg).
// No ea[] operands -- register direction/number/select all come from the runtime-fetched
// extension word (see UOP_MOVEC_RC_TO_RN/UOP_MOVEC_RN_TO_RC in exec.h).
bind_opcode("0100 1110 0111 1010", 4, FAM_MOVEC, &disasm_MOVEC, 0, NULL, NULL, 0, OM_none);
bind_opcode("0100 1110 0111 1011", 4, FAM_MOVEC, &disasm_MOVEC, 0, NULL, NULL, 1, OM_none);

// MOVES: dr=0 in the ext word: EA->Rn, uses SFC; dr=1: Rn->EA, uses DFC.
{
    static const u32 moves_sizes[3] = {1, 2, 4};
    static const char *moves_size_bits[3] = {"0000 1110 00.. ....", "0000 1110 01.. ....", "0000 1110 10.. ...."};
    for (u32 szi = 0; szi < 3; szi++) {
        for (u32 m = 2; m < 8; m++) {
            for (u32 r = 0; r < 8; r++) {
                if ((m == 7) && (r >= 2)) continue;
                op1 = mk_ea(m, r);
                bind_opcode(moves_size_bits[szi], moves_sizes[szi], FAM_MOVES, &disasm_MOVES, (m << 3) | r, &op1, NULL, 0, OM_ea);
            }
        }
    }
}
