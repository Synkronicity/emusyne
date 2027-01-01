compiler::result compiler::emit_vmx(u32 op, std::string_view name, op_id id, u32 index) {
    const bool v128 = vmx128(id);
    const std::string_view base = v128 ? name.substr(0, name.size() - 3) : name; // for its letters, after an id matched
    const op_id bid = vmx_base(id);
    const u32 d = v128 ? (((op >> 21) & 31) | (((op >> 2) & 3) << 5)) : ((op >> 21) & 31);
    const u32 va = v128 ? (((op >> 16) & 31) | (((op >> 5) & 1) << 5) | (((op >> 10) & 1) << 6)) : ((op >> 16) & 31);
    const u32 vb = v128 ? (((op >> 11) & 31) | ((op & 3) << 5)) : ((op >> 11) & 31);
    const u32 ra = f_ra(op), rb = f_rb(op);
    // The effective address (rA|0) + rB, aligned down to its quadword, into T1 (the window offset).
    const auto quad_address = [&] {
        access k{};
        k.size = 16;
        k.indexed = true;
        effective(op, k, false);
        a.and_imm(T1, T1, ~15ull);
    };
    // Loads (lvebx, lvehx and lvewx load the whole aligned quadword: Xenia's choice, as ppc_vmx.cpp).
    // lvewx128 too (the interpreter's lvx_ into a VMX128 register, as lvx128).
    if (bid == op_id::lvx || bid == op_id::lvxl || bid == op_id::lvewx || (!v128 && (id == op_id::lvebx || id == op_id::lvehx))) {
        if (!room({ra, rb})) return result::end_before;
        uses_vec = true;
        quad_address();
        note_site(index);
        a.ldr_q_reg(0, WIN, T1);
        a.rev32_16b(vdst(d), 0);
        return result::done;
    }
    if (bid == op_id::stvx || bid == op_id::stvxl) {
        if (!room({ra, rb})) return result::end_before;
        uses_vec = true;
        quad_address();
        a.rev32_16b(0, vsrc(d));
        note_site(index);
        a.str_q_reg(0, WIN, T1);
        return result::done;
    }
    // lvsl/lvsr: the permute control, bytes sh + i (or 16 - sh + i) in big-endian order.
    if (bid == op_id::lvsl || bid == op_id::lvsr) {
        if (!room({ra, rb})) return result::end_before;
        uses_vec = true;
        access k{};
        k.size = 16;
        k.indexed = true;
        effective(op, k);
        a.and_imm(T2, T0, 15);
        if (bid == op_id::lvsr) a.neg(T2, T2), a.add_imm(T2, T2, 16);
        // Bytes 0..15 as the register holds them: each word's bytes reversed.
        a.ldr_q_literal(0, 0x0405060700010203ull, 0x0c0d0e0f08090a0bull);
        a.dup_16b_w(1, T2);
        a.add_16b(vdst(d), 0, 1);
        return result::done;
    }
    // Element-wise integer ops (rule 2): one NEON op each. The bytes of a VR lie each word
    // reversed, which an element-wise op does not see. A saturating one also sets VSCR[SAT] where
    // any element saturated: the wrapping result beside it, compared, without a branch.
    if (!v128) {
        struct vop { op_id id; u32 enc, size, wrap; };
        static constexpr vop ops[] = {
            {op_id::vaddubm, buffer::V_ADD, 0, 0}, {op_id::vadduhm, buffer::V_ADD, 1, 0},
            {op_id::vsububm, buffer::V_SUB, 0, 0}, {op_id::vsubuhm, buffer::V_SUB, 1, 0}, {op_id::vsubuwm, buffer::V_SUB, 2, 0},
            {op_id::vaddubs, buffer::V_UQADD, 0, buffer::V_ADD}, {op_id::vadduhs, buffer::V_UQADD, 1, buffer::V_ADD},
            {op_id::vadduws, buffer::V_UQADD, 2, buffer::V_ADD}, {op_id::vaddsbs, buffer::V_SQADD, 0, buffer::V_ADD},
            {op_id::vaddshs, buffer::V_SQADD, 1, buffer::V_ADD}, {op_id::vaddsws, buffer::V_SQADD, 2, buffer::V_ADD},
            {op_id::vsububs, buffer::V_UQSUB, 0, buffer::V_SUB}, {op_id::vsubuhs, buffer::V_UQSUB, 1, buffer::V_SUB},
            {op_id::vsubuws, buffer::V_UQSUB, 2, buffer::V_SUB}, {op_id::vsubsbs, buffer::V_SQSUB, 0, buffer::V_SUB},
            {op_id::vsubshs, buffer::V_SQSUB, 1, buffer::V_SUB}, {op_id::vsubsws, buffer::V_SQSUB, 2, buffer::V_SUB},
            {op_id::vmaxub, buffer::V_UMAX, 0, 0}, {op_id::vmaxuh, buffer::V_UMAX, 1, 0}, {op_id::vmaxsb, buffer::V_SMAX, 0, 0},
            {op_id::vmaxsh, buffer::V_SMAX, 1, 0}, {op_id::vminub, buffer::V_UMIN, 0, 0}, {op_id::vminuh, buffer::V_UMIN, 1, 0},
            {op_id::vminsb, buffer::V_SMIN, 0, 0}, {op_id::vminsh, buffer::V_SMIN, 1, 0},
            {op_id::vavgub, buffer::V_URHADD, 0, 0}, {op_id::vavguh, buffer::V_URHADD, 1, 0}, {op_id::vavguw, buffer::V_URHADD, 2, 0},
            {op_id::vavgsb, buffer::V_SRHADD, 0, 0}, {op_id::vavgsh, buffer::V_SRHADD, 1, 0}, {op_id::vavgsw, buffer::V_SRHADD, 2, 0},
            {op_id::vcmpequb, buffer::V_CMEQ, 0, 0}, {op_id::vcmpequh, buffer::V_CMEQ, 1, 0}, {op_id::vcmpequw, buffer::V_CMEQ, 2, 0},
            {op_id::vcmpgtub, buffer::V_CMHI, 0, 0}, {op_id::vcmpgtuh, buffer::V_CMHI, 1, 0}, {op_id::vcmpgtuw, buffer::V_CMHI, 2, 0},
            {op_id::vcmpgtsb, buffer::V_CMGT, 0, 0}, {op_id::vcmpgtsh, buffer::V_CMGT, 1, 0}, {op_id::vcmpgtsw, buffer::V_CMGT, 2, 0},
        };
        for (const vop &o : ops) {
            if (id != o.id) continue;
            if (o.wrap && !L.vscr) return result::end_before;
            uses_vec = true;
            vbase();
            vld(0, va);
            vld(1, vb);
            a.v3(o.enc, o.size, 2, 0, 1);
            vst(2, d);
            // A compare's record form (Rc, 0x400: the decoder names it alike): CR6 from the
            // result, 8 where every element is true, 2 where none is (record_cr6).
            if (o.enc == buffer::V_CMEQ || o.enc == buffer::V_CMHI || o.enc == buffer::V_CMGT) {
                if (op & 0x400) {
                    a.uminv_16b(3, 2);
                    a.fmov_w_s(T0, 3);
                    a.cmp_imm(T0, 0xff, false);
                    a.cset(T0, EQ, false);
                    a.umaxv_16b(3, 2);
                    a.fmov_w_s(T1, 3);
                    a.cmp_imm(T1, 0, false);
                    a.cset(T1, EQ, false);
                    a.lsl_imm(T0, T0, 3, false);
                    a.orr(T0, T0, T1, false, 0, 1);
                    a.str_off(T0, CPU, L.crf + 6, 1);
                }
            }
            if (o.wrap) {
                a.v3(o.wrap, o.size, 3, 0, 1);
                a.v3(buffer::V_CMEQ, o.size, 3, 2, 3);
                a.uminv_16b(3, 3);
                a.fmov_w_s(T0, 3);
                a.cmp_imm(T0, 0xff, false);
                a.cset(T0, NE, false);
                a.ldr_off(T1, CPU, L.vscr, 4);
                a.orr(T1, T1, T0, false);
                a.str_off(T1, CPU, L.vscr, 4);
            }
            return result::done;
        }
    }
    // mfvscr (ppc_vmx.cpp): the VSCR in vD's last word, the rest 0.
    if (id == op_id::mfvscr && L.vscr) {
        uses_vec = true;
        a.eor_16b(0, 0, 0);
        a.ldr_off(T0, CPU, L.vscr, 4);
        a.ins_s3(0, T0);
        vst(0, d);
        return result::done;
    }
    // mtvscr: NJ and SAT from vB's last word. Another NJ is another mode (ci::vec_off): on through a64_mode_stub, which
    // chooses the run state again.
    if (const u64 after = sf ? cia_now + 4 : ((cia_now + 4) & 0xffffffffull); id == op_id::mtvscr && L.vscr && native_modes() && !(keyed && after >> 31)) {
        uses_vec = true;
        vld(0, vb);
        a.umov_s3(T0, 0);
        a.mov_imm(T1, 1u << 16 | 1);
        a.and_(T0, T0, T1, false);
        a.ldr_off(T1, CPU, L.vscr, 4);
        a.str_off(T0, CPU, L.vscr, 4);
        a.eor(T1, T1, T0, false);
        const u32 same_nj = a.tbz(T1, 16);
        write_back();
        refund(index);
        a.ldr_off(T0, CPU, L.msr, 8);
        full_pc(T1, after);
        enter_mode();
        a.bind(same_nj, a.pos());
        return result::done;
    }
    if (bid == op_id::vand || bid == op_id::vandc || bid == op_id::vor || bid == op_id::vnor || bid == op_id::vxor) {
        uses_vec = true;
        const bool zero = bid == op_id::vxor && va == vb, flat = zero || (bid == op_id::vor && va == vb && vflat(va)); // (a move)
        const u32 x = zero ? 0 : vsrc(va), y = zero ? 0 : vsrc(vb), to = vdst(d);
        if (zero) a.movi_4s(to, 0, 0);
        else if (bid == op_id::vand) a.and_16b(to, x, y);
        else if (bid == op_id::vandc) a.bic_16b(to, x, y);
        else if (bid == op_id::vor) a.orr_16b(to, x, y);
        else if (bid == op_id::vxor) a.eor_16b(to, x, y);
        else a.orr_16b(0, x, y), a.not_16b(to, 0);
        if (flat) vset_flat(d);
        return result::done;
    }
    // vspltw: vB's word UIMM (Book I: the vA field; VMX128: bits 16-20) in every word.
    if (bid == op_id::vspltw) {
        uses_vec = true;
        const u32 element = ((op >> 16) & 31) % 4;
        const u32 y = vsrc(vb);
        const bool flat = vflat(vb);
        a.dup_4s_lane(vdst(d), y, element);
        if (flat) vset_flat(d);
        return result::done;
    }
    // vspltisw: SIMM (the same field, sign-extended) in every word.
    // Float compares (fcmp: each input flushed in non-Java mode; NaN compares false), with the
    // record form's CR6.
    if (bid == op_id::vcmpeqfp || bid == op_id::vcmpgefp || bid == op_id::vcmpgtfp) {
        uses_vec = true;
        flush_constants();
        for (u32 r = 0; r < 2; ++r) {
            const u32 from = r == 0 ? va : vb;
            vld(r, from);
            if (!vflat(from)) flush_lanes(r);
        }
        if (bid == op_id::vcmpeqfp) a.fcmeq_4s(2, 0, 1);
        else if (bid == op_id::vcmpgefp) a.fcmge_4s(2, 0, 1);
        else a.fcmgt_4s(2, 0, 1);
        vst(2, d);
        if (op & (v128 ? 0x40u : 0x400u)) { // the record form (VMX128's Rc is bit 6)
            a.uminv_16b(3, 2);
            a.fmov_w_s(T0, 3);
            a.cmp_imm(T0, 0xff, false);
            a.cset(T0, EQ, false);
            a.umaxv_16b(3, 2);
            a.fmov_w_s(T1, 3);
            a.cmp_imm(T1, 0, false);
            a.cset(T1, EQ, false);
            a.lsl_imm(T0, T0, 3, false);
            a.orr(T0, T0, T1, false, 0, 1);
            a.str_off(T0, CPU, L.crf + 6, 1);
        }
        return result::done;
    }
    // vcmpbfp (and vcmpbfp128): each word's bit 31 when vA > vB (not within), bit 30 when vA < -vB, a
    // NaN setting both (the interpreter's cmpbfp_), the inputs flushed as fcmp's; the record form's
    // CR6 bit 1 (EQ's place) when every word was within bounds. Native, not a call into C: Rise of
    // the Tomb Raider's culling ran it some 220,000 times a second through the interpreter.
    if (bid == op_id::vcmpbfp) {
        uses_vec = true;
        flush_constants();
        for (u32 r = 0; r < 2; ++r) {
            const u32 from = r == 0 ? va : vb;
            vld(r, from);
            if (!vflat(from)) flush_lanes(r);
        }
        a.fcmge_4s(2, 1, 0);    // a <= b
        a.fneg_4s(28, 1);       // -b
        a.fcmge_4s(3, 0, 28);   // a >= -b
        a.bic_16b(2, 31, 2);    // 0x80000000 where not a <= b
        a.mov_imm(T0, 0x40000000u);
        a.dup_4s_w(30, T0);
        a.bic_16b(3, 30, 3);    // 0x40000000 where not a >= -b
        a.orr_16b(2, 2, 3);
        vst(2, d);
        if (op & (v128 ? 0x40u : 0x400u)) {
            a.umaxv_16b(3, 2);
            a.fmov_w_s(T1, 3);
            a.cmp_imm(T1, 0, false);
            a.cset(T1, EQ, false);
            a.lsl_imm(T1, T1, 1, false);
            a.str_off(T1, CPU, L.crf + 6, 1);
        }
        return result::done;
    }
    // vsel: vA's bits where vC's are clear, vB's where set (a bsl with vC as the mask); vsel128's
    // mask is vD's old value.
    if (bid == op_id::vsel) {
        uses_vec = true;
        vld(2, v128 ? d : (op >> 6) & 31);
        const u32 x = vsrc(va), y = vsrc(vb);
        a.bsl_16b(2, y, x);
        vst(2, d);
        return result::done;
    }
    // vcmpequw128 (cmp_eq on words), its record form's CR6 by bit 6.
    if (id == op_id::vcmpequw128) {
        uses_vec = true;
        vld(0, va);
        vld(1, vb);
        a.v3(buffer::V_CMEQ, 2, 2, 0, 1);
        vst(2, d);
        if (op & 0x40) {
            a.uminv_16b(3, 2);
            a.fmov_w_s(T0, 3);
            a.cmp_imm(T0, 0xff, false);
            a.cset(T0, EQ, false);
            a.umaxv_16b(3, 2);
            a.fmov_w_s(T1, 3);
            a.cmp_imm(T1, 0, false);
            a.cset(T1, EQ, false);
            a.lsl_imm(T0, T0, 3, false);
            a.orr(T0, T0, T1, false, 0, 1);
            a.str_off(T0, CPU, L.crf + 6, 1);
        }
        return result::done;
    }
    // vsl/vsr: the whole register, as one big-endian 128-bit number, shifted left or right by vB's
    // byte 15's low three bits (shift_bits), in two general registers.
    if (!v128 && (id == op_id::vsl || id == op_id::vsr)) {
        uses_vec = true;
        vld(0, va);
        vld(1, vb);
        a.rev32_16b(0, 0);                 // bytes in element order
        a.fmov_x_d(T0, 0);
        a.rev64(T0, T0);                   // bytes 0-7: the high half
        a.umov_d1(T1, 0);
        a.rev64(T1, T1);                   // bytes 8-15: the low half
        a.umov_s3(T2, 1);                  // vB's word 3; its byte 15 is the word's low byte
        a.and_imm(T2, T2, 7, false);       // n
        a.mov_imm(T3, 64);
        a.sub(T3, T3, T2, false);          // 64 - n (64 where n is 0: a shift of 0 there, masked below)
        a.cmp_imm(T2, 0, false);
        if (id == op_id::vsl) {
            a.lsrv(T4, T1, T3);            // the low half's bits into the high
            a.csel(T4, ZR, T4, EQ);
            a.lslv(T0, T0, T2);
            a.orr(T0, T0, T4);
            a.lslv(T1, T1, T2);
        } else {
            a.lslv(T4, T0, T3);            // the high half's bits into the low
            a.csel(T4, ZR, T4, EQ);
            a.lsrv(T1, T1, T2);
            a.orr(T1, T1, T4);
            a.lsrv(T0, T0, T2);
        }
        a.rev64(T0, T0);
        a.rev64(T1, T1);
        a.fmov_d_x(2, T0);
        a.ins_d1(2, T1);
        a.rev32_16b(2, 2);
        vst(2, d);
        return result::done;
    }
    // vctsxs/vctuxs: floats times 2^UIMM to words, toward zero, saturating, NaN 0 (ctx). VSCR[SAT]
    // where an element saturated: judged on the input against the bounds scaled down (a result
    // of -2^31 is not saturated), signed: x >= 2^(31-s) or x < -2^(31-s); unsigned: x >= 2^(32-s)
    // or x <= -2^-s. NaN compares false. A denormal input truncates to 0 either way.
    // vcfpsxws128 and vcfpuxws128 are the same (ppc_vmx.cpp's ctx, UIMM in the same bits).
    if (((!v128 && (id == op_id::vctsxs || id == op_id::vctuxs)) || id == op_id::vcfpsxws128 || id == op_id::vcfpuxws128) && L.vscr) {
        const bool sign = id == op_id::vctsxs || id == op_id::vcfpsxws128;
        const u32 s = (op >> 16) & 31;
        uses_vec = true;
        vld(0, vb);
        a.fcvtz_4s(1, 0, sign, s);
        vst(1, d);
        const auto pow2 = [](i32 e) { return static_cast<u32>(127 + e) << 23; };
        a.mov_imm(T0, pow2(sign ? 31 - static_cast<i32>(s) : 32 - static_cast<i32>(s)));
        a.dup_4s_w(2, T0);
        a.fcmge_4s(2, 0, 2); // x >= the upper bound
        a.mov_imm(T0, (sign ? pow2(31 - static_cast<i32>(s)) : pow2(-static_cast<i32>(s))) | 0x80000000u);
        a.dup_4s_w(3, T0);
        if (sign) a.fcmgt_4s(3, 3, 0); // x < -2^(31-s)
        else a.fcmge_4s(3, 3, 0);      // x <= -2^-s
        a.orr_16b(2, 2, 3);
        a.umaxv_16b(2, 2);
        a.fmov_w_s(T0, 2);
        a.cmp_imm(T0, 0, false);
        a.cset(T0, NE, false);
        a.ldr_off(T1, CPU, L.vscr, 4);
        a.orr(T1, T1, T0, false);
        a.str_off(T1, CPU, L.vscr, 4);
        return result::done;
    }
    // vcfsx/vcfux, and VMX128's vcsxwfp128/vcuxwfp128 (VX128_3: UIMM in the same bits): words to
    // floats scaled by 2^-UIMM (cfx: no result is denormal, so one rounding is the C code's two).
    if ((!v128 && (id == op_id::vcfsx || id == op_id::vcfux)) || id == op_id::vcsxwfp128 || id == op_id::vcuxwfp128) {
        uses_vec = true;
        vld(0, vb);
        vmx_nearest_begin();
        a.cvtf_4s(1, 0, id == op_id::vcfsx || id == op_id::vcsxwfp128, (op >> 16) & 31);
        vmx_nearest_end();
        vst(1, d);
        vset_flat(d);
        return result::done;
    }
    // Element-order ops (rule 2). A VR's halfword element i is NEON lane i ^ 1 and byte element i
    // lane i ^ 3 (each word's bytes reversed): rev32 turns the storage into element order and back.
    if (!v128) {
        if (id == op_id::vupkhsh || id == op_id::vupklsh || id == op_id::vupkhsb || id == op_id::vupklsb) {
            uses_vec = true;
            vbase();
            vld(0, vb);
            const bool low = name[4] == 'l', bytes = name.back() == 'b';
            if (bytes) {
                a.rev32_16b(0, 0);
                if (low) a.sxtl2_8h(1, 0);
                else a.sxtl_8h(1, 0);
                a.rev32_8h(1, 1);
            } else {
                a.rev32_8h(0, 0);
                if (low) a.sxtl2_4s(1, 0);
                else a.sxtl_4s(1, 0);
            }
            vst(1, d);
            return result::done;
        }
        if (id == op_id::vpkuwum || id == op_id::vpkuhum) {
            uses_vec = true;
            vbase();
            vld(0, va);
            vld(1, vb);
            if (id == op_id::vpkuwum) {
                a.xtn_4h(2, 0);
                a.xtn2_8h(2, 1);
                a.rev32_8h(2, 2);
            } else {
                a.rev32_8h(0, 0);
                a.rev32_8h(1, 1);
                a.xtn_8b(2, 0);
                a.xtn2_16b(2, 1);
                a.rev32_16b(2, 2);
            }
            vst(2, d);
            return result::done;
        }
        if (id == op_id::vsplth || id == op_id::vspltb) {
            uses_vec = true;
            vbase();
            vld(0, vb);
            const u32 element = (op >> 16) & 31;
            if (id == op_id::vsplth) a.dup_8h_lane(1, 0, (element & 7) ^ 1);
            else a.dup_16b_lane(1, 0, (element & 15) ^ 3);
            vst(1, d);
            return result::done;
        }
        if (id == op_id::vspltish || id == op_id::vspltisb) {
            uses_vec = true;
            vbase();
            const i32 imm = static_cast<i32>(((op >> 16) & 31) << 27) >> 27;
            a.mov_imm(T0, static_cast<u64>(static_cast<i64>(imm)));
            if (id == op_id::vspltish) a.dup_8h_w(0, T0);
            else a.dup_16b_w(0, T0);
            vst(0, d);
            return result::done;
        }
    }
    // vupkhsb128/vupklsb128: vA 0 the byte unpacks, 0x60 the halfword ones (ppc_vmx.cpp's
    // unpack128); any other vA the machine's (it stops there). Thread 4's in Dishonored's cell, ~29
    // million calls into C a run before.
    if (v128 && (bid == op_id::vupkhsb || bid == op_id::vupklsb) && (va == 0 || va == 0x60)) {
        uses_vec = true;
        vld(0, vb);
        const bool low = bid == op_id::vupklsb;
        if (va == 0) {
            a.rev32_16b(0, 0);
            if (low) a.sxtl2_8h(1, 0);
            else a.sxtl_8h(1, 0);
            a.rev32_8h(1, 1);
        } else {
            a.rev32_8h(0, 0);
            if (low) a.sxtl2_4s(1, 0);
            else a.sxtl_4s(1, 0);
        }
        vst(1, d);
        return result::done;
    }
    // vpkshus (and vpkshus128): signed halfwords to unsigned bytes, saturating, vA's then vB's (as
    // vpkuhum's element order). VSCR[SAT] where a halfword lay outside 0-255: its byte widened back
    // differs.
    if (bid == op_id::vpkshus && L.vscr) {
        uses_vec = true;
        vld(0, va);
        vld(1, vb);
        a.rev32_8h(0, 0);
        a.rev32_8h(1, 1);
        a.sqxtun_8b(2, 0);
        a.sqxtun2_16b(2, 1);
        a.uxtl_8h(3, 2);
        a.uxtl2_8h(4, 2);
        a.cmeq_8h(3, 3, 0);
        a.cmeq_8h(4, 4, 1);
        a.and_16b(3, 3, 4);
        a.uminv_16b(3, 3);
        a.fmov_w_s(T0, 3);
        a.cmp_imm(T0, 0xff, false);
        a.cset(T0, NE, false);
        a.ldr_off(T1, CPU, L.vscr, 4);
        a.orr(T1, T1, T0, false);
        a.str_off(T1, CPU, L.vscr, 4);
        a.rev32_16b(2, 2);
        vst(2, d);
        return result::done;
    }
    // Byte and halfword shifts by each element of vB modulo the element's bits (its low three or
    // four bits), negated for the right shifts: each lane against its own (the two registers'
    // lanes in the same order, so the storage order does not matter).
    if (!v128 && (id == op_id::vslb || id == op_id::vsrb || id == op_id::vsrab || id == op_id::vslh || id == op_id::vsrh ||
                  id == op_id::vsrah)) {
        const bool half = id == op_id::vslh || id == op_id::vsrh || id == op_id::vsrah;
        const bool left = id == op_id::vslb || id == op_id::vslh, arithmetic = id == op_id::vsrab || id == op_id::vsrah;
        uses_vec = true;
        vld(0, va);
        vld(1, vb);
        a.movz(T0, half ? 15 : 7, 0, false);
        if (half) a.dup_8h_w(2, T0);
        else a.dup_16b_w(2, T0);
        a.and_16b(1, 1, 2);
        if (!left) {
            if (half) a.neg_8h(1, 1);
            else a.neg_16b(1, 1);
        }
        if (half) {
            if (arithmetic) a.sshl_8h(0, 0, 1);
            else a.ushl_8h(0, 0, 1);
        } else {
            if (arithmetic) a.sshl_16b(0, 0, 1);
            else a.ushl_16b(0, 0, 1);
        }
        vst(0, d);
        return result::done;
    }
    if (bid == op_id::vspltisw) {
        uses_vec = true;
        const i32 imm = static_cast<i32>(((op >> 16) & 31) << 27) >> 27;
        if (imm >= 0) a.movi_4s(vdst(d), static_cast<u32>(imm), 0);
        else a.movi_4s(0, static_cast<u32>(~imm), 0), a.not_16b(vdst(d), 0);
        if (imm <= 0) vset_flat(d); // (zeros, or NaNs; 1 to 15 are denormals)
        return result::done;
    }
    // Floating point (ppc_vmx.cpp's fp2/fp3 and the dot products), in non-Java mode: a denormal
    // input or result a zero of its sign (VSCR[NJ] is part of the VEC context's condition, so
    // native code always flushes). The flush is lane masks, not the host's FZ mode, so where a
    // result is tiny is decided after rounding, as the C code decides it (and an FPCR write pair costs an M4 16 ns, a flush
    // under one: only a long loop would win by it). The multiply-adds round the product to single, flushed as any result
    // is, before adding.
    {
        enum { none, ADD, SUB, MUL, MADD, NMSUB, MSUM3, MSUM4, RECIP, RSQRT } k = none;
        // The operands: x, y, z for madd(x, y, z) = x * y + z.
        u32 x = va, y = vb, z = vb;
        const u32 vc = (op >> 6) & 31;
        if (bid == op_id::vaddfp) k = ADD;
        else if (bid == op_id::vsubfp) k = SUB;
        else if (id == op_id::vmulfp128) k = MUL;
        else if (id == op_id::vmaddfp) k = MADD, x = va, y = vc, z = vb;
        else if (id == op_id::vnmsubfp) k = NMSUB, x = va, y = vc, z = vb;
        else if (id == op_id::vmaddfp128) k = MADD, x = va, y = vb, z = d;
        else if (id == op_id::vmaddcfp128) k = MADD, x = va, y = d, z = vb;
        else if (id == op_id::vnmsubfp128) k = NMSUB, x = va, y = vb, z = d;
        else if (id == op_id::vmsum3fp128) k = MSUM3;
        else if (id == op_id::vmsum4fp128) k = MSUM4;
        // The estimates are the host's exact functions here (ppc_vmx.cpp): 1/x and 1/sqrt(x).
        else if (bid == op_id::vrefp) k = RECIP, x = vb, y = vb;
        else if (bid == op_id::vrsqrtefp) k = RSQRT, x = vb, y = vb;
        if (k != none) {
            uses_vec = true;
            vbase();
            flush_constants();
            // An operand: where it is held, or in v(q), flushed, where it may need it.
            const auto operand = [&](u32 q, u32 from) -> u32 {
                const u32 held = vsrc(from);
                if (vflat(from)) return held;
                a.orr_16b(q, held, held);
                flush_lanes(q);
                return q;
            };
            const u32 p = operand(0, x), m = y == x ? p : operand(1, y);
            vmx_nearest_begin();
            if (k == RECIP || k == RSQRT) {
                if (k == RSQRT) a.fsqrt_4s(0, p);
                a.fmov_4s_one(2);
                a.fdiv_4s(2, 2, k == RSQRT ? 0 : p);
            } else if (k == ADD) a.fadd_4s(2, p, m);
            else if (k == SUB) a.fsub_4s(2, p, m);
            else if (k == MUL) a.fmul_4s(2, p, m);
            else if (k == MADD || k == NMSUB) {
                const u32 add = operand(3, z);
                a.fmul_4s(2, p, m);
                flush_lanes(2);
                if (k == MADD) a.fadd_4s(2, 2, add);
                else a.fneg_4s(3, add), a.fadd_4s(2, 2, 3), a.fneg_4s(2, 2);
            } else {
                // Each product flushed, a three-term sum's fourth +0; (p0 + p1) + (p2 + p3) splatted.
                a.fmul_4s(2, p, m);
                flush_lanes(2);
                if (k == MSUM3) a.ins_s3(2, ZR);
                a.faddp_4s(2, 2, 2);
                a.faddp_4s(2, 2, 2);
                a.dup_4s_lane(2, 2, 0);
            }
            vmx_nearest_end();
            flush_lanes(2);
            vst(2, d);
            vset_flat(d);
            return result::done;
        }
    }
    // vexptefp and vlogefp (and their VMX128 forms): ppc_vmx.cpp's estimate_exp2 and estimate_log2,
    // operation for operation (rule 2, and rule 7's lockstep): the inputs flushed as fp1's, the
    // polynomials' multiply-adds fused (fmla), the special lanes chosen by masks, the result
    // flushed. Scratch v0-v8.
    if (bid == op_id::vexptefp || bid == op_id::vlogefp) {
        uses_vec = true;
        const auto splat = [&](u32 v, u32 value) {
            a.mov_imm(T0, value);
            a.dup_4s_w(v, T0);
        };
        // Horner's steps from v(q) with t in v(t), each coefficient splatted into v(c): q = q*t + c.
        const auto horner = [&](u32 q, u32 t, u32 c, std::initializer_list<u32> coefficients) {
            for (u32 k : coefficients) {
                splat(c, k);
                a.fmla_4s(c, q, t);
                std::swap(q, c);
            }
            return q;
        };
        const auto fbits = [](float f) { return std::bit_cast<u32>(f); };
        flush_constants();
        vld(0, vb);
        if (!vflat(vb)) flush_lanes(0);
        vmx_nearest_begin();
        u32 r;
        if (bid == op_id::vexptefp) {
            splat(6, fbits(0.5f));
            a.fadd_4s(1, 0, 6);
            a.frintm_4s(1, 1); // n
            a.fsub_4s(2, 0, 1); // f
            splat(3, fbits(1.535336188319500E-4f));
            const u32 q = horner(3, 2, 4, {fbits(1.339887440266574E-3f), fbits(9.618437357674640E-3f), fbits(5.550332471162809E-2f),
                                           fbits(2.402264791363012E-1f), fbits(6.931472028550421E-1f), fbits(1.0f)});
            a.fcvtzs_4s(1, 1);
            a.shl_4s(1, 1, 23);
            a.add_4s(q, q, 1); // p's exponent plus n
            splat(5, fbits(128.0f));
            a.fcmge_4s(5, 0, 5);
            splat(6, 0x7f800000u);
            a.bsl_16b(5, 6, q); // x >= 128: +inf
            splat(6, fbits(-126.0f));
            a.fcmgt_4s(6, 6, 0);
            a.bic_16b(5, 5, 6); // x < -126: +0
            r = 5;
        } else {
            a.ushr_4s(1, 0, 23);
            splat(7, 0xff);
            a.and_16b(1, 1, 7);
            splat(7, 127);
            a.sub_4s(1, 1, 7); // e
            splat(7, 0x007fffffu);
            a.and_16b(2, 0, 7);
            splat(7, 0x3f800000u);
            a.orr_16b(2, 2, 7); // the mantissa in [1, 2)
            splat(7, 0x3fb504f3u);
            a.fcmgt_4s(3, 2, 7); // above sqrt(2): halved, e + 1
            splat(7, 0x00800000u);
            a.and_16b(4, 3, 7);
            a.sub_4s(2, 2, 4);
            a.sub_4s(1, 1, 3);
            a.scvtf_4s(1, 1);
            splat(7, fbits(1.0f));
            a.fsub_4s(3, 2, 7); // t
            a.fmul_4s(4, 3, 3); // z
            splat(5, fbits(7.0376836292E-2f));
            const u32 q = horner(5, 3, 6, {fbits(-1.1514610310E-1f), fbits(1.1676998740E-1f), fbits(-1.2420140846E-1f), fbits(1.4249322787E-1f),
                                           fbits(-1.6668057665E-1f), fbits(2.0000714765E-1f), fbits(-2.4999993993E-1f),
                                           fbits(3.3333331174E-1f)});
            a.fmul_4s(q, 4, q); // z * q
            a.fmul_4s(q, 3, q); // y = t * (z * q)
            splat(7, fbits(-0.5f));
            a.fmla_4s(q, 4, 7); // y + z * -0.5
            splat(7, fbits(0.44269504088896340736f));
            a.fmul_4s(8, q, 7); // w = y * LOG2EA
            a.fmla_4s(8, 3, 7); // w + t * LOG2EA
            a.fadd_4s(8, 8, q);
            a.fadd_4s(8, 8, 3);
            a.fadd_4s(8, 8, 1); // + e
            splat(6, 0x7f800000u);
            a.fcmeq_4s(5, 0, 6);
            a.bsl_16b(5, 6, 8); // +inf: +inf
            a.movi_4s(7, 0, 0);
            a.fcmeq_4s(6, 0, 7);
            splat(4, 0xff800000u);
            a.bsl_16b(6, 4, 5); // a zero: -inf
            a.fcmgt_4s(5, 7, 0);
            splat(4, 0x7fc00000u);
            a.bsl_16b(5, 4, 6); // below zero: the default NaN
            r = 5;
        }
        // A NaN: itself, quieted.
        a.fcmeq_4s(6, 0, 0);
        splat(7, 0x00400000u);
        a.orr_16b(7, 0, 7);
        a.bsl_16b(6, r, 7);
        vmx_nearest_end();
        flush_lanes(6);
        vst(6, d);
        vset_flat(d);
        return result::done;
    }
    // lvlx/lvrx: the quadword's bytes from the address on, at the left (lvlx), or those before it,
    // at the right (lvrx); zeros elsewhere. A tbl of the quadword as it lies (big-endian order)
    // with indices i + sh (lvlx) or i + sh - 16 (lvrx): those out of range give the zeros.
    if (bid == op_id::lvlx || bid == op_id::lvlxl || bid == op_id::lvrx || bid == op_id::lvrxl) {
        if (!room({ra, rb})) return result::end_before;
        uses_vec = true;
        access k{};
        k.size = 16;
        k.indexed = true;
        effective(op, k);
        a.and_imm(T2, T0, 15);
        if (base[2] == 'r') a.sub_imm(T2, T2, 16);
        a.and_imm(T1, T1, ~15ull);
        note_site(index);
        a.ldr_q_reg(0, WIN, T1);
        a.ldr_q_literal(1, 0x0405060700010203ull, 0x0c0d0e0f08090a0bull); // each word's bytes the other way round, as a register holds them
        a.dup_16b_w(2, T2);
        a.add_16b(1, 1, 2);
        a.tbl_16b(vdst(d), 0, 1);
        return result::done;
    }
    // vmrghh/vmrglh/vmrghb/vmrglb: zip1 or zip2 in element order (rev32 there and back).
    if (bid == op_id::vmrghh || bid == op_id::vmrglh || bid == op_id::vmrghb || bid == op_id::vmrglb) {
        uses_vec = true;
        const bool bytes = base.back() == 'b';
        const auto order = [&](u32 r) {
            if (bytes) a.rev32_16b(r, r);
            else a.rev32_8h(r, r);
        };
        vld(0, va);
        vld(1, vb);
        order(0);
        order(1);
        a.v3(base[4] == 'h' ? buffer::V_ZIP1 : buffer::V_ZIP2, bytes ? 0 : 1, 2, 0, 1);
        order(2);
        vst(2, d);
        return result::done;
    }
    // vrlh/vrlb: each element rotated left by its vB element's low bits (n): x << n | x >> (w - n),
    // element-wise (the lanes' order is no matter): ushl by n and by n - w.
    if (bid == op_id::vrlh || bid == op_id::vrlb) {
        uses_vec = true;
        const bool bytes = bid == op_id::vrlb;
        const u32 size = bytes ? 0 : 1, w = bytes ? 8 : 16;
        vld(0, va);
        vld(1, vb);
        a.movz(T0, w - 1, 0, false);
        if (bytes) a.dup_16b_w(2, T0);
        else a.dup_8h_w(2, T0);
        a.and_16b(1, 1, 2);
        a.v3(buffer::V_USHL, size, 3, 0, 1);
        a.movz(T0, w, 0, false);
        if (bytes) a.dup_16b_w(2, T0);
        else a.dup_8h_w(2, T0);
        a.v3(buffer::V_SUB, size, 1, 1, 2);
        a.v3(buffer::V_USHL, size, 4, 0, 1);
        a.orr_16b(3, 3, 4);
        vst(3, d);
        return result::done;
    }
    // Word-lane integer ops: a register's lane i is its word i, so these are NEON's .4s forms.
    if (bid == op_id::vadduwm || bid == op_id::vmaxuw || bid == op_id::vminuw || bid == op_id::vmaxsw || bid == op_id::vminsw ||
        bid == op_id::vslw || bid == op_id::vsrw || bid == op_id::vsraw || bid == op_id::vmrghw || bid == op_id::vmrglw) {
        uses_vec = true;
        if (bid == op_id::vmrghw || bid == op_id::vmrglw) {
            const u32 x = vsrc(va), y = vsrc(vb);
            const bool flat = vflat(va) && vflat(vb);
            if (bid == op_id::vmrghw) a.zip1_4s(vdst(d), x, y);
            else a.zip2_4s(vdst(d), x, y);
            if (flat) vset_flat(d);
            return result::done;
        }
        vld(0, va);
        vld(1, vb);
        if (bid == op_id::vadduwm) a.add_4s(0, 0, 1);
        else if (bid == op_id::vmaxuw) a.umax_4s(0, 0, 1);
        else if (bid == op_id::vminuw) a.umin_4s(0, 0, 1);
        else if (bid == op_id::vmaxsw) a.smax_4s(0, 0, 1);
        else if (bid == op_id::vminsw) a.smin_4s(0, 0, 1);
        else {
            // By each word of vB modulo 32: its low five bits, negated for the right shifts.
            a.movz(T0, 31, 0, false);
            a.dup_4s_w(2, T0);
            a.and_16b(1, 1, 2);
            if (bid != op_id::vslw) a.neg_4s(1, 1);
            if (bid == op_id::vsraw) a.sshl_4s(0, 0, 1);
            else a.ushl_4s(0, 0, 1);
        }
        vst(0, d);
        return result::done;
    }
    // vpermwi128: word i of vD is word (PERM >> (6 - 2i)) & 3 of vB, PERM's low five bits in 16-20,
    // its high three in 6-8: a tbl with constant indices.
    if (id == op_id::vpermwi128) {
        uses_vec = true;
        const u32 perm = ((op >> 16) & 31) | (((op >> 6) & 7) << 5);
        const bool flat = vflat(vb);
        if (!no_flat()) { // a splat, a rotation, or the words that move one by one
            const auto word = [&](u32 i) { return (perm >> (6 - 2 * i)) & 3; };
            const u32 y = vsrc(vb);
            if (word(0) == word(1) && word(0) == word(2) && word(0) == word(3)) a.dup_4s_lane(vdst(d), y, word(0));
            else if (word(1) == ((word(0) + 1) & 3) && word(2) == ((word(0) + 2) & 3) && word(3) == ((word(0) + 3) & 3)) a.ext_16b(vdst(d), y, y, 4 * word(0));
            else {
                a.orr_16b(2, y, y);
                for (u32 i = 0; i < 4; ++i)
                    if (word(i) != i) a.ins_s_lane(2, i, y, word(i));
                vst(2, d);
            }
            if (flat) vset_flat(d);
            return result::done;
        }
        u64 half[2] = {0, 0};
        for (u32 i = 0; i < 4; ++i) {
            const u32 w = (perm >> (6 - 2 * i)) & 3;
            for (u32 k = 0; k < 4; ++k) half[i / 2] |= static_cast<u64>(4 * w + k) << (8 * (4 * (i % 2) + k));
        }
        vld(0, vb);
        a.mov_imm(T0, half[0]);
        a.mov_imm(T1, half[1]);
        a.fmov_d_x(1, T0);
        a.ins_d1(1, T1);
        a.tbl_16b(0, 0, 1);
        vst(0, d);
        return result::done;
    }
    // vperm: byte i of vD is byte (vC's byte i & 31) of vA then vB, big-endian: a two-register tbl
    // of the big-endian bytes. vperm128 (VX128_2): the same, vC in bits 6-8 (v0-v7).
    if (bid == op_id::vperm) {
        uses_vec = true;
        const u32 vc = v128 ? (op >> 6) & 7 : (op >> 6) & 31;
        // A register holds its bytes each word the other way round: byte i at i ^ 3, the control's as the operands' and the
        // result's. So the control's bytes as they lie, each index ^ 3, no operand turned.
        vld(0, va);
        vld(1, vb);
        const u32 control = vsrc(vc);
        a.movi_16b(3, 31);
        a.and_16b(2, control, 3);
        a.movi_16b(3, 3);
        a.eor_16b(2, 2, 3);
        a.tbl2_16b(vdst(d), 0, 2);
        return result::done;
    }
    // vslo/vsro: vA shifted by whole octets, (vB's byte 15 >> 3) & 15 of them, zeros in: a tbl of the
    // big-endian bytes with indices i + n or i - n (those out of range the zeros).
    if (bid == op_id::vslo || bid == op_id::vsro) {
        uses_vec = true;
        vld(0, va);
        vld(1, vb);
        a.umov_s3(T2, 1);
        a.ubfm(T2, T2, 3, 6, false);
        if (bid == op_id::vsro) a.neg(T2, T2, false);
        a.rev32_16b(0, 0);
        a.mov_imm(T3, 0x0706050403020100ull);
        a.mov_imm(T4, 0x0f0e0d0c0b0a0908ull);
        a.fmov_d_x(1, T3);
        a.ins_d1(1, T4);
        a.dup_16b_w(2, T2);
        a.add_16b(1, 1, 2);
        a.tbl_16b(0, 0, 1);
        a.rev32_16b(0, 0);
        vst(0, d);
        return result::done;
    }
    // stvewx: the word of vS the address names, at the address aligned to 4. Where the cache holds
    // vS, from its register (word i of 4 is its d half i >> 1, shifted by 32 where i is odd): a
    // dirty vS is not stored first. Else from its home.
    if (bid == op_id::stvewx) {
        if (!room({ra, rb})) return result::end_before;
        uses_vec = true;
        use(USE_VKEY + d, false);
        const u32 h = vr_host[d] != 0xff ? vhold(d, true) : 0xff;
        if (h == 0xff) vbase();
        access k{};
        k.size = 4;
        k.indexed = true;
        effective(op, k);
        a.and_imm(T1, T1, ~3ull);
        if (h != 0xff) {
            a.fmov_x_d(T2, h);
            a.umov_d1(T3, h);
            a.tst_imm(T0, 8);
            a.csel(T2, T3, T2, NE);
            a.and_imm(T3, T0, 4);
            a.lsl_imm(T3, T3, 3); // 32 for the half's upper word
            a.lsrv(T2, T2, T3);
        } else {
            a.ubfm(T2, T0, 2, 3, false); // (ea >> 2) & 3
            add_const(T3, D1, vreg(d));
            a.ldr_w_scaled(T2, T3, T2);
        }
        a.rev32(T2, T2);
        note_site(index);
        a.str_reg(T2, WIN, T1, 4);
        return result::done;
    }
    // stvlx/stvrx (ppc_vmx.cpp): vS's bytes from its start to the end of the address's quadword
    // (stvlx), or its last sh bytes (sh = ea & 15; none where 0) from the quadword's start (stvrx):
    // as stores of 16, 8, 4, 2 and 1 bytes by the count's bits, never a byte outside them (no
    // read-modify-write of another thread's bytes). All in one quadword: the first store faults
    // where any would.
    if (bid == op_id::stvlx || bid == op_id::stvlxl || bid == op_id::stvrx || bid == op_id::stvrxl) {
        if (!room({ra, rb})) return result::end_before;
        uses_vec = true;
        access k{};
        k.size = 16;
        k.indexed = true;
        effective(op, k);
        const u32 from = vsrc(d);
        a.and_imm(T2, T0, 15);
        a.rev32_16b(0, from); // its bytes in order
        std::vector<u32> done;
        if (base[3] == 'r') {
            // The last sh bytes to the aligned address: a tbl by i + 16 - sh brings them to the front. An aligned address: none.
            done.push_back(a.cbz(T2, 0, false));
            a.and_imm(T1, T1, ~15ull);
            a.ldr_q_literal(1, 0x1716151413121110ull, 0x1f1e1d1c1b1a1918ull);
            a.dup_16b_w(2, T2);
            a.v3(buffer::V_SUB, 0, 1, 1, 2);
            a.tbl_16b(0, 0, 1);
            a.add(T1, WIN, T1);
        } else {
            // The first 16 - sh to the address; an aligned one: the whole register.
            a.add(T1, WIN, T1);
            const u32 part = a.cbnz(T2, 0, false);
            note_site(index);
            a.str_q(0, T1, 0);
            done.push_back(a.b());
            a.bind(part, a.pos());
            a.neg(T2, T2, false); // (its low four bits, all that is looked at)
        }
        a.fmov_x_d(T3, 0);
        a.umov_d1(T4, 0);
        for (u32 size : {8u, 4u, 2u, 1u}) {
            const u32 skip = a.tbz(T2, static_cast<u32>(std::countr_zero(size)));
            note_site(index);
            a.str_off(T3, T1, 0, size);
            if (size > 1) {
                a.add_imm(T1, T1, size);
                if (size == 8) a.mov(T3, T4);
                else a.lsr_imm(T3, T3, 8 * size);
            }
            a.bind(skip, a.pos());
        }
        for (u32 at : done) a.bind(at, a.pos());
        return result::done;
    }
    // vpkuwus and vpkuhus (and their 128 forms): unsigned words to halfwords, or halfwords to bytes,
    // with unsigned saturation, vA's then vB's (the interpreter's pack<.., true>); VSCR[SAT] where a
    // narrowed value widened back differs from its element. Native, not calls into C (Rise of the
    // Tomb Raider: some 3,000 a second between them).
    if (bid == op_id::vpkuwus || bid == op_id::vpkuhus) {
        if (!L.vscr) return result::end_before;
        uses_vec = true;
        vld(0, va);
        vld(1, vb);
        if (bid == op_id::vpkuwus) {
            a.uqxtn_4h(2, 0);
            a.uqxtn2_8h(2, 1);
            a.uxtl_4s(3, 2);
            a.uxtl2_4s(4, 2);
            a.v3(buffer::V_CMEQ, 2, 3, 3, 0);
            a.v3(buffer::V_CMEQ, 2, 4, 4, 1);
        } else {
            a.rev32_8h(0, 0);
            a.rev32_8h(1, 1);
            a.uqxtn_8b(2, 0);
            a.uqxtn2_16b(2, 1);
            a.uxtl_8h(3, 2);
            a.uxtl2_8h(4, 2);
            a.cmeq_8h(3, 3, 0);
            a.cmeq_8h(4, 4, 1);
        }
        a.and_16b(3, 3, 4);
        a.uminv_16b(3, 3);
        a.fmov_w_s(T0, 3);
        a.cmp_imm(T0, 0xff, false);
        a.cset(T0, NE, false);
        a.ldr_off(T1, CPU, L.vscr, 4);
        a.orr(T1, T1, T0, false);
        a.str_off(T1, CPU, L.vscr, 4);
        if (bid == op_id::vpkuwus) a.rev32_8h(2, 2);
        else a.rev32_16b(2, 2);
        vst(2, d);
        return result::done;
    }
    // vpkswss: words to halfwords with signed saturation, vA's then vB's (element i at lane i ^ 1);
    // VSCR[SAT] where any narrowed value differs from its word.
    if (bid == op_id::vpkswss) {
        if (!L.vscr) return result::end_before;
        uses_vec = true;
        vld(0, va);
        vld(1, vb);
        a.sqxtn_4h(2, 0);
        a.sqxtn2_8h(2, 1);
        a.sxtl_4s(3, 2);
        a.sxtl2_4s(4, 2);
        a.v3(buffer::V_CMEQ, 2, 3, 3, 0);
        a.v3(buffer::V_CMEQ, 2, 4, 4, 1);
        a.and_16b(3, 3, 4);
        a.uminv_16b(3, 3);
        a.fmov_w_s(T0, 3);
        a.cmp_imm(T0, 0xff, false);
        a.cset(T0, NE, false);
        a.ldr_off(T1, CPU, L.vscr, 4);
        a.orr(T1, T1, T0, false);
        a.str_off(T1, CPU, L.vscr, 4);
        a.rev32_8h(2, 2);
        vst(2, d);
        return result::done;
    }
    // stvebx: the byte of vS the address names (element b at byte b ^ 3, as the words lie), at the address. Where the cache
    // holds vS, from its register (lane L = b ^ 3 of 16 is its d half L >> 3, shifted by 8 * (L & 7)), as stvehx. Just Cause 2
    // left native code for it ~430,000 times a second (its loop at 82ccf3d4).
    if (id == op_id::stvebx) {
        if (!room({ra, rb})) return result::end_before;
        uses_vec = true;
        use(USE_VKEY + d, false);
        const u32 h = vr_host[d] != 0xff ? vhold(d, true) : 0xff;
        if (h == 0xff) vbase();
        access k{};
        k.size = 1;
        k.indexed = true;
        effective(op, k);
        if (h != 0xff) {
            a.fmov_x_d(T2, h);
            a.umov_d1(T3, h);
            a.tst_imm(T0, 8);
            a.csel(T2, T3, T2, NE);
            a.ubfm(T3, T0, 0, 2, false); // ea & 7
            a.eor_imm(T3, T3, 3, false);
            a.lsl_imm(T3, T3, 3, false);
            a.lsrv(T2, T2, T3);
        } else {
            a.ubfm(T2, T0, 0, 3, false); // ea & 15
            a.eor_imm(T2, T2, 3, false);
            add_const(T3, D1, vreg(d));
            a.ldr_reg(T2, T3, T2, 1);
        }
        note_site(index);
        a.str_reg(T2, WIN, T1, 1);
        return result::done;
    }
    // stvehx: the halfword of vS the address names (element h at lane h ^ 1, as the words lie), at
    // the address aligned to 2. Where the cache holds vS, from its register (lane L = h ^ 1 of 8 is
    // its d half L >> 2, shifted by 16 * (L & 3)), as stvewx.
    if (id == op_id::stvehx) {
        if (!room({ra, rb})) return result::end_before;
        uses_vec = true;
        use(USE_VKEY + d, false);
        const u32 h = vr_host[d] != 0xff ? vhold(d, true) : 0xff;
        if (h == 0xff) vbase();
        access k{};
        k.size = 2;
        k.indexed = true;
        effective(op, k);
        a.and_imm(T1, T1, ~1ull);
        if (h != 0xff) {
            a.fmov_x_d(T2, h);
            a.umov_d1(T3, h);
            a.tst_imm(T0, 8);
            a.csel(T2, T3, T2, NE);
            a.ubfm(T3, T0, 1, 2, false); // (ea >> 1) & 3
            a.eor_imm(T3, T3, 1, false);
            a.lsl_imm(T3, T3, 4, false);
            a.lsrv(T2, T2, T3);
        } else {
            a.ubfm(T2, T0, 1, 3, false); // (ea >> 1) & 7
            a.eor_imm(T2, T2, 1, false);
            a.lsl_imm(T2, T2, 1, false);
            add_const(T3, D1, vreg(d));
            a.ldr_reg(T2, T3, T2, 2);
        }
        a.rev16(T2, T2);
        note_site(index);
        a.str_reg(T2, WIN, T1, 2);
        return result::done;
    }
    // vupkd3d128 (ppc_vmx.cpp's unpack_d3d), its Direct3D type in IMM's high three bits: D3DCOLOR,
    // NORMSHORT2/4 and FLOAT16_2/4 (the packed 10- and 20-bit formats are the interpreter's).
    if (id == op_id::vupkd3d128) {
        const u32 type = ((op >> 16) & 31) >> 2;
        if (type != 0 && type != 1 && type != 3 && type != 4 && type != 5) return d3d_call(op, type <= 6);
        uses_vec = true;
        vld(0, vb);
        // The two-field forms' words 2 and 3: 0 and 1.0f, under the fields (ext with [0, 1.0f]).
        const auto two_fields = [&](u32 r) {
            a.mov_imm(T0, 0x3f80000000000000ull);
            a.fmov_d_x(6, T0);
            a.ext_16b(r, r, 6, 8);
        };
        if (type == 0) {
            // D3DCOLOR: word 3's bytes (16-23, 8-15, 0-7, 24-31) each the low byte of a word, | 1.0f.
            a.mov_imm(T0, 0xFFFFFF0DFFFFFF0Eull);
            a.mov_imm(T1, 0xFFFFFF0FFFFFFF0Cull);
            a.fmov_d_x(1, T0);
            a.ins_d1(1, T1);
            a.tbl_16b(2, 0, 1);
            a.fmov_4s_one(3);
            a.orr_16b(3, 2, 3);
        } else if (type == 1 || type == 4) {
            // NORMSHORT: 3.0f's bits plus each halfword sign-extended (words 2 and 3's, high half
            // first); -32768 a quiet NaN.
            a.rev32_8h(1, 0);
            a.sxtl2_4s(1, 1);
            a.fmov_4s_imm(2, 0x08); // 3.0f
            a.add_4s(3, 1, 2);
            a.mov_imm(T0, 0xFFFF8000u);
            a.dup_4s_w(4, T0);
            a.v3(buffer::V_CMEQ, 2, 4, 1, 4);
            a.mov_imm(T0, 0x7fc00000u);
            a.dup_4s_w(5, T0);
            a.bsl_16b(4, 5, 3);
            if (type == 1) two_fields(4);
            a.orr_16b(3, 4, 4);
        } else {
            // FLOAT16 (from_half, in integers): m = (h & 0x7fff) << 13; a normal's m + (112 << 23),
            // an infinity's or NaN's that plus as much again, a denormal's (m + (113 << 23)) as a float
            // less 2^-14 (exact); the sign over it.
            a.rev32_8h(1, 0);
            a.uxtl2_4s(1, 1);       // h
            a.shl_4s(2, 1, 17);
            a.ushr_4s(2, 2, 4);     // m
            a.ushr_4s(3, 2, 23);    // the exponent field
            a.ushr_4s(4, 1, 15);
            a.shl_4s(4, 4, 31);     // the sign
            a.movi_4s(5, 0x38, 24); // 112 << 23
            a.add_4s(6, 2, 5);      // a normal's
            a.movi_4s(7, 31, 0);
            a.v3(buffer::V_CMEQ, 2, 7, 3, 7);
            a.and_16b(7, 7, 5);
            a.add_4s(6, 6, 7);      // an infinity's or NaN's
            a.movi_4s(7, 0x80, 16); // 1 << 23
            a.add_4s(1, 6, 7);
            a.add_4s(5, 5, 7);      // 2^-14
            a.fsub_4s(1, 1, 5);     // a denormal's
            a.cmeq0_4s(3, 3);
            a.bsl_16b(3, 1, 6);
            a.orr_16b(3, 3, 4);
            if (type == 3) two_fields(3);
        }
        vst(3, d);
        return result::done;
    }
    // vpkd3d128 (ppc_vmx.cpp's pack_d3d, place_d3d), its Direct3D type in IMM's high three bits,
    // its placement in IMM's low two (pack) and bits 6-7 (shift): D3DCOLOR, NORMSHORT2/4 and
    // FLOAT16_2/4 (the packed 10- and 20-bit formats, and pack 0, are the interpreter's).
    if (id == op_id::vpkd3d128) {
        const u32 imm = (op >> 16) & 31, type = imm >> 2, pack = imm & 3, shift = (op >> 6) & 3;
        if ((type != 0 && type != 1 && type != 3 && type != 4 && type != 5) || pack == 0) return d3d_call(op, type <= 6 && pack != 0);
        uses_vec = true;
        vld(0, vb);
        // The packed words into v2 (p: words 2 and 3, the rest 0).
        if (type == 3 || type == 5) {
            // FLOAT16 (to_half): fcvtn with the FPCR rounding toward zero (F16C's mode there); its
            // NaNs, overflows and denormals are to_half's. Halves (s0, s1, s2, s3) to lanes
            // (5, 4, 7, 6), or FLOAT16_2's two to (7, 6).
            a.mrs_fpcr(T0);
            a.orr_imm(T1, T0, 3ull << 22);
            a.msr_fpcr(T1);
            a.fcvtn_4h(2, 0);
            a.msr_fpcr(T0);
            a.rev32_8h(2, 2);
            a.movi_4s(1, 0, 0);
            a.ext_16b(2, 1, 2, type == 5 ? 8 : 4);
        } else {
            // The clamp (clamp_bias, x86's maxps then minps): m = f > lo ? f : lo, then m < hi ? m : hi
            // (a NaN lo); each field the low bits of a lane, gathered by a tbl.
            const bool color = type == 0;
            a.mov_imm(T0, color ? 0x40400000u : 0x403f8001u);
            a.dup_4s_w(1, T0);
            a.mov_imm(T0, color ? 0x404000ffu : 0x40407fffu);
            a.dup_4s_w(2, T0);
            a.fcmgt_4s(3, 0, 1);
            a.bsl_16b(3, 0, 1);
            a.fcmgt_4s(4, 2, 3);
            a.bsl_16b(4, 3, 2);
            const u64 high = color ? 0x0C000408FFFFFFFFull : type == 4 ? 0x09080D0C01000504ull : 0x01000504FFFFFFFFull;
            a.movn(T0, 0, 0);
            a.mov_imm(T1, high);
            a.fmov_d_x(1, T0);
            a.ins_d1(1, T1);
            a.tbl_16b(2, 4, 1);
        }
        // The placement: p's words 2 and 3 into vD's as Xenia's permutes put them.
        vld(3, d);
        if (pack == 1) a.ins_s_lane(3, 3 - shift, 2, 3);
        else if (shift < 3) {
            a.ins_s_lane(3, 2 - shift, 2, 2);
            a.ins_s_lane(3, 3 - shift, 2, 3);
        } else if (pack == 2) a.ins_s_lane(3, 0, 2, 3);
        else a.ins_s_lane(3, 3, 2, 2);
        vst(3, d);
        return result::done;
    }
    // vrfin/vrfiz/vrfip/vrfim (fp1 of nearbyint, trunc, ceil, floor): each input's denormal a zero
    // of its sign; no result is a denormal.
    if (bid == op_id::vrfin || bid == op_id::vrfiz || bid == op_id::vrfip || bid == op_id::vrfim) {
        uses_vec = true;
        vld(0, vb);
        a.mov_imm(T0, 0x7f800000u);
        a.dup_4s_w(30, T0);
        a.mov_imm(T0, 0x80000000u);
        a.dup_4s_w(31, T0);
        a.and_16b(29, 0, 30);
        a.cmeq0_4s(29, 29);
        a.and_16b(28, 0, 31);
        a.bsl_16b(29, 28, 0);
        const char m = base[4];
        if (m == 'n') a.frintn_4s(2, 29);
        else if (m == 'z') a.frintz_4s(2, 29);
        else if (m == 'p') a.frintp_4s(2, 29);
        else a.frintm_4s(2, 29);
        vst(2, d);
        return result::done;
    }
    // vmaxfp/vminfp (ppc_vmx.cpp's fmax_vmx, fmin_vmx), in non-Java mode: each input's denormal a
    // zero of its sign; a NaN operand gives that NaN quieted, vA's first; +0 above -0 (the host's
    // fmax and fmin, whose NaN choice differs, for the rest).
    if (bid == op_id::vmaxfp || bid == op_id::vminfp) {
        uses_vec = true;
        vld(0, va);
        vld(1, vb);
        a.mov_imm(T0, 0x7f800000u);
        a.dup_4s_w(30, T0);
        a.mov_imm(T0, 0x80000000u);
        a.dup_4s_w(31, T0);
        for (u32 r : {0u, 1u}) {
            a.and_16b(29, r, 30);
            a.cmeq0_4s(29, 29);
            a.and_16b(28, r, 31);
            a.bsl_16b(29, 28, r);
            a.orr_16b(r, 29, 29);
        }
        if (bid == op_id::vmaxfp) a.fmax_4s(2, 0, 1);
        else a.fmin_4s(2, 0, 1);
        // The NaN lanes: vB's quieted where vB is one, then vA's where vA is one.
        a.movi_4s(5, 0x40, 16); // the quiet bit
        a.fcmeq_4s(3, 1, 1);
        a.orr_16b(4, 1, 5);
        a.bsl_16b(3, 2, 4);
        a.fcmeq_4s(2, 0, 0);
        a.orr_16b(4, 0, 5);
        a.bsl_16b(2, 3, 4);
        vst(2, d);
        return result::done;
    }
    // vrlimi128: vB rotated left by z words, the words IMM selects (bit 3 word 0 ... bit 0 word 3)
    // put into vD.
    if (id == op_id::vrlimi128) {
        uses_vec = true;
        const u32 mask = (op >> 16) & 15, z = (op >> 6) & 3;
        if (!no_flat()) { // a rotation, or word by word
            const bool flat = (vflat(d) || mask == 15) && (vflat(vb) || !mask);
            const u32 y = vsrc(vb);
            if (mask == 15) a.ext_16b(vdst(d), y, y, 4 * z);
            else {
                vld(0, d);
                for (u32 i = 0; i < 4; ++i)
                    if (mask >> (3 - i) & 1) a.ins_s_lane(0, i, y, (i + z) & 3);
                vst(0, d);
            }
            if (flat) vset_flat(d);
            return result::done;
        }
        vld(0, d);
        vld(1, vb);
        if (z) a.ext_16b(1, 1, 1, 4 * z);
        u64 lo = 0, hi = 0;
        if (mask & 8) lo |= 0xffffffffull;
        if (mask & 4) lo |= 0xffffffff00000000ull;
        if (mask & 2) hi |= 0xffffffffull;
        if (mask & 1) hi |= 0xffffffff00000000ull;
        a.mov_imm(T0, lo);
        a.mov_imm(T1, hi);
        a.fmov_d_x(2, T0);
        a.ins_d1(2, T1);
        a.bsl_16b(2, 1, 0);
        vst(2, d);
        return result::done;
    }
    // vsldoi: bytes sh..sh+15 of vA then vB, big-endian: an ext between rev32s.
    if (bid == op_id::vsldoi) {
        uses_vec = true;
        const u32 sh = (op >> 6) & 15;
        if (!(sh & 3) && !no_flat()) { // whole words: as they lie
            const bool flat = vflat(va) && vflat(vb);
            const u32 x = vsrc(va), y = vsrc(vb);
            a.ext_16b(vdst(d), x, y, sh);
            if (flat) vset_flat(d);
            return result::done;
        }
        vld(0, va);
        vld(1, vb);
        a.rev32_16b(0, 0);
        a.rev32_16b(1, 1);
        a.ext_16b(0, 0, 1, sh);
        a.rev32_16b(0, 0);
        vst(0, d);
        return result::done;
    }
    // A VMX op without an inline form, that only computes (no memory, no VSCR write that would
    // change the context): the interpreter's own handler, called from native code, its operands and
    // result through the CPU's registers in memory, the host at nearest around it (VMX rounds so),
    // instead of leaving native code for it (rule 1: a call, not an exit).
    if (pure_vmx(name)) {
        const op_entry *e = PPC::decode(op);
        if (!e || !e->exec || no_vmx_calls()) return result::end_before;
        uses_vec = true;
        return call_interpreter(op, e);
    }
    return result::end_before;
}
