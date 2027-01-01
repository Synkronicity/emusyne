front::result front::emit_branch(u32 op, std::string_view name) {
    const bool lk = op & 1, aa = op & 2;
    const auto next_address = [&](u64 x) { return sf ? x : (x & 0xffffffffull); };
    const u64 next = next_address(cia + 4);
    u64 target = 0;
    if (name == "b") {
        const u64 li = static_cast<u64>(static_cast<i64>(static_cast<i32>((op & 0x03fffffc) << 6) >> 6));
        target = next_address(aa ? li : cia + li);
    } else if (name == "bc") {
        const u64 bd = static_cast<u64>(static_cast<i64>(static_cast<i16>(op & 0xfffc)));
        target = next_address(aa ? bd : cia + bd);
    }
    if ((next >> 32) || (target >> 32)) return result::end_before;
    const u32 bo = (op >> 21) & 31, bi = (op >> 16) & 31;
    const u32 kind = name == "b" ? 3 : name == "bc" ? 0 : name == "bclr" ? 1 : 2;
    if (kind == 2 && !(bo & 4)) return result::end_before;
    const bool back = loop_back && !has_follow && !lk &&
                      (((kind == 0 || kind == 3) && target == trace_start) || (kind == 1 && (bo & 0x14) == 0x14));
    if (has_follow) {
        const bool ok = kind == 3 ? follow_ea == target
                        : kind == 0 ? !lk && (follow_ea == target || follow_ea == next)
                        : kind == 1 ? !lk && (bo & 0x14) == 0x14
                                    : false;
        if (!ok) return result::end_before;
    }
    // XBOX360_JIT_MIR_BRANCH_CLEAN=1: a trace's branch stores the dirty FPRs and VRs first (the
    // direct tier's default since CoD2's screen-bounds loop, its cause not found), to compare.
    static const bool branch_clean = test_env("XBOX360_JIT_MIR_BRANCH_CLEAN") != nullptr;
    if (branch_clean && (has_follow || back)) {
        for (u32 r = 0; r < 32; ++r)
            if (fdirty >> r & 1) I2(MIR_DMOV, M(MIR_T_D, L.fpr + 8 * r, cpu), R(fr[r]));
        for (u32 k = 0; k < 128; ++k)
            if (vdirty[k / 64] >> (k % 64) & 1) I2(MIR_VMOV, VM(L.vr + 16 * k, cpu), R(vrv[k]));
        fdirty = 0, vdirty[0] = vdirty[1] = 0;
    }
    if (kind == 3) {
        if (lk) st(MIR_T_I64, L.lr, cpu, KU(next));
        if (back) {
            back_edge();
            return result::end_after;
        }
        if (has_follow) return result::follow;
        write_back();
        dispatch(target);
        return result::end_after;
    }
    const bool use_ctr = kind != 2 && !(bo & 4);
    const bool cond_always = bo & 0x10, cond_set = bo & 8;
    // The dynamic target first (bclr reads LR before LK writes it).
    MIR_reg_t dyn{};
    if (kind == 1 || kind == 2) {
        dyn = op3(MIR_AND, R(ld(MIR_T_I64, kind == 1 ? L.lr : L.ctr, cpu)), K(~3ll));
        if (!sf) dyn = zext32(R(dyn));
    }
    // Taken: a compare-and-branch on the field's last compare where the trace made it (LT, GT, EQ),
    // else a 0/1 value from CTR and the CR bit.
    const compared &cf = cmp[bi >> 2];
    const bool fused = kind == 0 && !cond_always && !use_ctr && cf.valid && (bi & 3) != 3;
    MIR_reg_t taken{};
    if (!fused && (use_ctr || !cond_always)) {
        MIR_reg_t ctr_ok{}, cond_ok{};
        if (use_ctr) {
            const MIR_reg_t ctr = op3(MIR_SUB, R(ld(MIR_T_I64, L.ctr, cpu)), K(1));
            st(MIR_T_I64, L.ctr, cpu, R(ctr));
            const MIR_reg_t tested = sf ? ctr : zext32(R(ctr));
            ctr_ok = op3((bo & 2) ? MIR_EQ : MIR_NE, R(tested), K(0));
        }
        if (!cond_always) {
            cond_ok = cr_bit(bi);
            if (!cond_set) cond_ok = op3(MIR_XOR, R(cond_ok), K(1));
        }
        taken = ctr_ok && cond_ok ? op3(MIR_AND, R(ctr_ok), R(cond_ok)) : ctr_ok ? ctr_ok : cond_ok;
    }
    if (lk) st(MIR_T_I64, L.lr, cpu, KU(next));
    // A branch to `l` when the branch is (or is not) taken.
    const auto branch_if = [&](bool want, MIR_label_t l) {
        if (fused) {
            const u32 b = bi & 3;
            bool yes = cond_set == want; // branch where the bit is set
            MIR_insn_code_t c;
            if (b == 0) c = yes ? (cf.sign ? MIR_BLT : MIR_UBLT) : (cf.sign ? MIR_BGE : MIR_UBGE);
            else if (b == 1) c = yes ? (cf.sign ? MIR_BGT : MIR_UBGT) : (cf.sign ? MIR_BLE : MIR_UBLE);
            else c = yes ? MIR_BEQ : MIR_BNE;
            br3(c, l, cf.x, cf.y);
        } else if (!taken) {
            if (want) jmp(l); // always taken
        } else {
            br2(want ? MIR_BT : MIR_BF, l, R(taken));
        }
    };
    if (back && kind == 1) {
        // Round again where LR is the start, else out to LR.
        // (back requires bo 0x14 here: always taken.)
        const MIR_label_t out = label();
        br3(MIR_BNE, out, R(dyn), KU(trace_start));
        back_edge();
        bind(out);
        write_back();
        dispatch_reg(dyn, sf);
        return result::end_after;
    }
    if (has_follow && kind == 1) {
        // A return the trace expects (bo 0x14: always taken): on where LR is that address.
        const MIR_label_t on = label();
        br3(MIR_BEQ, on, R(dyn), KU(follow_ea));
        write_back();
        dispatch_reg(dyn, sf);
        bind(on);
        return result::follow;
    }
    if (has_follow) {
        // On the side the trace follows; out on the other.
        const bool want = follow_ea == target;
        const MIR_label_t on = label();
        branch_if(want, on);
        write_back();
        dispatch(want ? next : target);
        bind(on);
        return result::follow;
    }
    if (back) {
        const MIR_label_t round = label();
        branch_if(true, round);
        write_back();
        dispatch(next);
        bind(round);
        back_edge();
        return result::end_after;
    }
    const MIR_label_t to_taken = label();
    branch_if(true, to_taken);
    write_back();
    dispatch(next);
    bind(to_taken);
    write_back();
    if (kind == 0) dispatch(target);
    else dispatch_reg(dyn, sf);
    return result::end_after;
}
