namespace {
// Whether the words round a return address are a polling loop's: the call (bl) before it; at it a load
// (lwz, lbz, lhz, ld) from a base register; then a compare of the loaded register (cmpw/cmplw, cmpd/cmpld,
// cmpwi/cmplwi) and a conditional branch on that compare's field, no CTR, back to before the call, within
// 256 instructions: `while (*p > n) { ...; Sleep(0); }`.
bool poll_loop_words(u32 call, u32 load, u32 compare, u32 branch, u64 ra) {
    if ((call >> 26) != 18 || (call & 3) != 1) return false;
    const u32 lop = load >> 26;
    if (!(lop == 32 || lop == 34 || lop == 40 || (lop == 58 && (load & 3) == 0))) return false;
    const u32 rt = (load >> 21) & 31, rb = (load >> 16) & 31;
    if (!rb || rb == rt) return false;
    const u32 cop = compare >> 26;
    if (cop == 31) {
        const u32 xo = (compare >> 1) & 0x3ff;
        if ((xo != 0 && xo != 32) || (compare & 1)) return false;
    } else if (cop != 10 && cop != 11) {
        return false;
    }
    if (((compare >> 16) & 31) != rt || ((compare >> 22) & 1)) return false;
    const u32 crf = (compare >> 23) & 7;
    if ((branch >> 26) != 16 || (branch & 3) != 0) return false;
    const u32 bo = (branch >> 21) & 31, bi = (branch >> 16) & 31;
    if (!(bo & 4) || (bo & 16) || (bi >> 2) != crf) return false;
    const i64 bd = static_cast<i16>(branch & 0xfffc);
    const u64 target = ra + 8 + static_cast<u64>(bd);
    return bd < 0 && target < ra - 4 && ra + 8 - target <= 1024;
}

// Whether the loop goes round again with the registers as they are: the compare's field as the compare
// sets it, the branch's condition on it.
bool poll_goes_round(const PPC::core &c, u32 compare, u32 branch) {
    const u32 op = compare >> 26, ra = (compare >> 16) & 31;
    const bool wide = (compare >> 21) & 1;
    u64 a = c.regs.gpr[ra], b;
    bool sign;
    if (op == 31) {
        b = c.regs.gpr[(compare >> 11) & 31];
        sign = ((compare >> 1) & 0x3ff) == 0;
    } else if (op == 11) {
        b = static_cast<u64>(static_cast<i64>(static_cast<i16>(compare & 0xffff)));
        sign = true;
    } else {
        b = compare & 0xffff;
        sign = false;
    }
    if (!wide) {
        a = sign ? static_cast<u64>(static_cast<i64>(static_cast<i32>(a))) : static_cast<u32>(a);
        b = sign ? static_cast<u64>(static_cast<i64>(static_cast<i32>(b))) : static_cast<u32>(b);
    }
    const bool lt = sign ? static_cast<i64>(a) < static_cast<i64>(b) : a < b;
    const bool gt = sign ? static_cast<i64>(a) > static_cast<i64>(b) : a > b;
    const u32 field = (lt ? 8u : 0u) | (gt ? 4u : 0u) | (a == b ? 2u : 0u) | ((c.regs.xer >> 31) & 1u);
    const u32 bo = (branch >> 21) & 31, bi = (branch >> 16) & 31;
    return ((field >> (3 - (bi & 3))) & 1) == ((bo >> 3) & 1);
}

u32 poll_load_bytes(u32 load) {
    switch (load >> 26) {
    case 34: return 1;
    case 40: return 2;
    case 58: return 8;
    default: return 4;
    }
}
} // namespace
