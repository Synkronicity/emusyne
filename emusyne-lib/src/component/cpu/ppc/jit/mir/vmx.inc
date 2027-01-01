// The vector unit (VMX and VMX128), the direct tier's semantics op for op (ppc_jit.cpp emit_vmx,
// after ppc_vmx.cpp), its NEON through the MIR fork's raw ops on V128 variables. A VR lies as the
// direct tier keeps it: words in element order, each word host-endian, so a quadword in memory
// (big-endian) is its bytes rev32'd; a halfword element i is NEON lane i ^ 1, a byte i lane i ^ 3.
#define NE(call) enc([&](a64::buffer &b) { b.call; })
// XBOX360_JIT_SKIP=name,name,... (the direct tier's too): native code stops before those instructions.
bool mir_skipped(std::string_view name) {
    static const std::string list = [] {
        const char *v = test_env("XBOX360_JIT_SKIP");
        return v ? "," + std::string(v) + "," : std::string();
    }();
    return !list.empty() && list.find("," + std::string(name) + ",") != std::string::npos;
}

front::result front::emit_vmx(u32 op, std::string_view name, u32 index) {
    if (mir_skipped(name)) return result::end_before;
    const op_entry *e = PPC::decode(op);
    if (!e || name.empty() || (name[0] != 'v' && !name.starts_with("lv") && !name.starts_with("stv"))) return result::end_before;
    const op_id id = e->id;
    const bool v128 = vmx128(id);
    const std::string_view base = v128 ? name.substr(0, name.size() - 3) : name;
    const op_id bid = vmx_base(id);
    const u32 d = v128 ? (((op >> 21) & 31) | (((op >> 2) & 3) << 5)) : ((op >> 21) & 31);
    const u32 va = v128 ? (((op >> 16) & 31) | (((op >> 5) & 1) << 5) | (((op >> 10) & 1) << 6)) : ((op >> 16) & 31);
    const u32 vb = v128 ? (((op >> 11) & 31) | ((op & 3) << 5)) : ((op >> 11) & 31);
    const u32 ra = f_ra(op), rb = f_rb(op);
    using a64::buffer;
    const auto rev32 = [&](MIR_reg_t x) { return v1(NE(rev32_16b(0, 0)), x); };
    // (rA|0) + rB, and its window offset aligned down to the quadword.
    const auto ea_of = [&] { return ra == 0 ? op2(MIR_MOV, R(g[rb])) : op3(MIR_ADD, R(g[ra]), R(g[rb])); };
    const auto quad_offset = [&](MIR_reg_t ea) { return op3(MIR_AND, R(window_offset(ea)), KU(~15ull)); };
    // A quadword from the window, as it lies (big-endian bytes), its own site.
    const auto load_quad = [&](MIR_reg_t off) {
        const u32 id_ = site(index);
        const MIR_reg_t q = VT();
        I2(MIR_VMOV, R(q), marked(MIR_new_mem_op(ctx, MIR_T_V128, 0, win, off, 1), id_));
        keep_alive(id_);
        return q;
    };
    // CR6 for a vector compare's record form: 8 where every element is true, 2 where none is.
    const auto record_cr6 = [&](MIR_reg_t m) {
        const MIR_reg_t all = op3(MIR_EQ, R(op3(MIR_AND, R(vtoi(NE(fmov_w_s(0, 0)), v1(NE(uminv_16b(0, 0)), m))), K(0xff))), K(0xff));
        const MIR_reg_t none = op3(MIR_EQ, R(op3(MIR_AND, R(vtoi(NE(fmov_w_s(0, 0)), v1(NE(umaxv_16b(0, 0)), m))), K(0xff))), K(0));
        st(MIR_T_U8, L.crf + 6, cpu, R(op3(MIR_OR, R(op3(MIR_LSH, R(all), K(3))), R(op3(MIR_LSH, R(none), K(1))))));
        cmp[6].valid = false;
    };
    // VSCR[SAT] |= where any byte of m is non-zero.
    const auto sat_if_any = [&](MIR_reg_t m) {
        const MIR_reg_t any = op3(MIR_NE, R(op3(MIR_AND, R(vtoi(NE(fmov_w_s(0, 0)), v1(NE(umaxv_16b(0, 0)), m))), K(0xff))), K(0));
        st(MIR_T_U32, L.vscr, cpu, R(op3(MIR_OR, R(ld(MIR_T_U32, L.vscr, cpu)), R(any))));
    };

    // Loads (lvebx, lvehx and lvewx load the whole aligned quadword: Xenia's choice, as ppc_vmx.cpp).
    // lvewx128 too (the interpreter's lvx_ into a VMX128 register, as lvx128).
    if (bid == op_id::lvx || bid == op_id::lvxl || bid == op_id::lvewx || (!v128 && (id == op_id::lvebx || id == op_id::lvehx))) {
        uses_vec = true;
        vset(d, rev32(load_quad(quad_offset(ea_of()))));
        return result::done;
    }
    if (bid == op_id::stvx || bid == op_id::stvxl) {
        uses_vec = true;
        const MIR_reg_t off = quad_offset(ea_of());
        const MIR_reg_t v = rev32(vget(d)); // made before the site
        const u32 id_ = site(index);
        I2(MIR_VMOV, marked(MIR_new_mem_op(ctx, MIR_T_V128, 0, win, off, 1), id_), R(v));
        keep_alive(id_);
        return result::done;
    }
    // lvsl/lvsr: the permute control, bytes sh + i (or 16 - sh + i) in big-endian order.
    if (bid == op_id::lvsl || bid == op_id::lvsr) {
        uses_vec = true;
        MIR_reg_t sh = op3(MIR_AND, R(ea_of()), K(15));
        if (bid == op_id::lvsr) sh = op3(MIR_SUB, K(16), R(sh));
        // Bytes 0..15 as the register holds them: each word's bytes reversed.
        vset(d, v2(NE(add_16b(0, 0, 0)), vconst(0x0405060700010203ull, 0x0c0d0e0f08090a0bull), vdup8(R(sh))));
        return result::done;
    }
    // lvlx/lvrx: the quadword's bytes from the address on, at the left (lvlx), or those before it, at
    // the right (lvrx); zeros elsewhere: a tbl with indices i + sh (lvlx) or i + sh - 16 (lvrx).
    if (bid == op_id::lvlx || bid == op_id::lvlxl || bid == op_id::lvrx || bid == op_id::lvrxl) {
        uses_vec = true;
        const MIR_reg_t ea = ea_of();
        MIR_reg_t sh = op3(MIR_AND, R(ea), K(15));
        if (base[2] == 'r') sh = op3(MIR_SUB, R(sh), K(16));
        const MIR_reg_t q = load_quad(quad_offset(ea));
        const MIR_reg_t idx = v2(NE(add_16b(0, 0, 0)), vconst(0x0706050403020100ull, 0x0f0e0d0c0b0a0908ull), vdup8(R(sh)));
        vset(d, rev32(v2(NE(tbl_16b(0, 0, 0)), q, idx)));
        return result::done;
    }
    // Element-wise integer ops: one NEON op each (a VR's bytes lie each word reversed, which an
    // element-wise op does not see). A saturating one also sets VSCR[SAT] where any element
    // saturated: the wrapping result beside it, compared.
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
            // (x and y are the VRs' own variables: everything read from them before vD is written,
            // which may be one of them.)
            const MIR_reg_t x = vget(va), y = vget(vb);
            const MIR_reg_t r = v2(NE(v3(o.enc, o.size, 0, 0, 0)), x, y);
            if (o.wrap) {
                const MIR_reg_t w = v2(NE(v3(o.wrap, o.size, 0, 0, 0)), x, y);
                sat_if_any(v1(NE(not_16b(0, 0)), v2(NE(v3(buffer::V_CMEQ, o.size, 0, 0, 0)), r, w)));
            }
            vset(d, r);
            if ((o.enc == buffer::V_CMEQ || o.enc == buffer::V_CMHI || o.enc == buffer::V_CMGT) && (op & 0x400)) record_cr6(r);
            return result::done;
        }
    }
    if (bid == op_id::vand || bid == op_id::vandc || bid == op_id::vor || bid == op_id::vnor || bid == op_id::vxor) {
        uses_vec = true;
        const MIR_reg_t x = vget(va), y = vget(vb);
        MIR_reg_t r;
        if (bid == op_id::vand) r = v2(NE(and_16b(0, 0, 0)), x, y);
        else if (bid == op_id::vandc) r = v2(NE(bic_16b(0, 0, 0)), x, y);
        else if (bid == op_id::vor) r = v2(NE(orr_16b(0, 0, 0)), x, y);
        else if (bid == op_id::vxor) r = v2(NE(eor_16b(0, 0, 0)), x, y);
        else r = v1(NE(not_16b(0, 0)), v2(NE(orr_16b(0, 0, 0)), x, y));
        vset(d, r);
        return result::done;
    }
    // vspltw: vB's word UIMM (Book I: the vA field; VMX128: bits 16-20) in every word.
    if (bid == op_id::vspltw) {
        uses_vec = true;
        const u32 element = ((op >> 16) & 31) % 4;
        vset(d, v1(NE(dup_4s_lane(0, 0, element)), vget(vb)));
        return result::done;
    }
    // vspltisw: SIMM (the same field, sign-extended) in every word.
    if (bid == op_id::vspltisw) {
        uses_vec = true;
        const i32 imm = static_cast<i32>(((op >> 16) & 31) << 27) >> 27;
        vset(d, vdup32(KU(static_cast<u32>(imm))));
        return result::done;
    }
    // vsel: vA's bits where vC's are clear, vB's where set (a bsl with vC as the mask); vsel128's mask
    // is vD's old value.
    if (bid == op_id::vsel) {
        uses_vec = true;
        const MIR_reg_t mask = vget(v128 ? d : (op >> 6) & 31);
        vset(d, v2t(NE(bsl_16b(0, 0, 0)), mask, vget(vb), vget(va)));
        return result::done;
    }
    // vcmpequw128 (cmp_eq on words), its record form's CR6 by bit 6.
    if (id == op_id::vcmpequw128) {
        uses_vec = true;
        const MIR_reg_t r = v2(NE(v3(buffer::V_CMEQ, 2, 0, 0, 0)), vget(va), vget(vb));
        vset(d, r);
        if (op & 0x40) record_cr6(r);
        return result::done;
    }
    // vmrghh/vmrglh/vmrghb/vmrglb: zip1 or zip2 in element order (rev32 there and back).
    if (bid == op_id::vmrghh || bid == op_id::vmrglh || bid == op_id::vmrghb || bid == op_id::vmrglb) {
        uses_vec = true;
        const bool bytes = base.back() == 'b';
        const auto order = [&](MIR_reg_t x) { return bytes ? rev32(x) : v1(NE(rev32_8h(0, 0)), x); };
        const MIR_reg_t r = v2(NE(v3(base[4] == 'h' ? buffer::V_ZIP1 : buffer::V_ZIP2, bytes ? 0 : 1, 0, 0, 0)), order(vget(va)), order(vget(vb)));
        vset(d, order(r));
        return result::done;
    }
    // vrlh/vrlb: each element rotated left by its vB element's low bits (n): ushl by n and n - w. (x86-64 has no
    // variable byte or halfword shift before AVX-512: vrlb the interpreter's there; vrlh through words, below.)
    if (bid == op_id::vrlb && X86_HOST) return result::end_before;
    // x86-64's vrlh: each word's two halfwords apart, each copied into both halves of a word (h:h), shifted left by its
    // own count as a word (AVX2's vpsllvd): the rotated halfword is then the word's upper half. Per halfword position,
    // so the same in any lane layout vA and vB share. (The kernel's 0x80131764: 86% of CoD2's exits at the end of a run.)
    if (bid == op_id::vrlh && X86_HOST) {
        uses_vec = true;
        const MIR_reg_t x = vget(va), b = vget(vb);
        const MIR_reg_t low_half = vconst(0x0000ffff0000ffffull, 0x0000ffff0000ffffull);
        const MIR_reg_t high_half = vconst(0xffff0000ffff0000ull, 0xffff0000ffff0000ull);
        const MIR_reg_t nibble = vconst(0x0000000f0000000full, 0x0000000f0000000full);
        const MIR_reg_t low2 = v2(NE(orr_16b(0, 0, 0)), v2(NE(and_16b(0, 0, 0)), x, low_half), v1(NE(shl_4s(0, 0, 16)), x));
        const MIR_reg_t high2 = v2(NE(orr_16b(0, 0, 0)), v2(NE(and_16b(0, 0, 0)), x, high_half), v1(NE(ushr_4s(0, 0, 16)), x));
        const MIR_reg_t n_low = v2(NE(and_16b(0, 0, 0)), b, nibble);
        const MIR_reg_t n_high = v2(NE(and_16b(0, 0, 0)), v1(NE(ushr_4s(0, 0, 16)), b), nibble);
        const MIR_reg_t low = v1(NE(ushr_4s(0, 0, 16)), v2(NE(ushl_4s(0, 0, 0)), low2, n_low));
        const MIR_reg_t high = v2(NE(and_16b(0, 0, 0)), v2(NE(ushl_4s(0, 0, 0)), high2, n_high), high_half);
        vset(d, v2(NE(orr_16b(0, 0, 0)), high, low));
        return result::done;
    }
    if (bid == op_id::vrlh || bid == op_id::vrlb) {
        uses_vec = true;
        const bool bytes = bid == op_id::vrlb;
        const u32 size = bytes ? 0 : 1, w = bytes ? 8 : 16;
        const auto dup = [&](u32 v) { return bytes ? vdup8(K(v)) : vdup16(K(v)); };
        const MIR_reg_t x = vget(va);
        const MIR_reg_t n = v2(NE(and_16b(0, 0, 0)), vget(vb), dup(w - 1));
        const MIR_reg_t left = v2(NE(v3(buffer::V_USHL, size, 0, 0, 0)), x, n);
        const MIR_reg_t back = v2(NE(v3(buffer::V_USHL, size, 0, 0, 0)), x, v2(NE(v3(buffer::V_SUB, size, 0, 0, 0)), n, dup(w)));
        vset(d, v2(NE(orr_16b(0, 0, 0)), left, back));
        return result::done;
    }
    // Word-lane integer ops: a register's lane i is its word i, so these are NEON's .4s forms.
    if (bid == op_id::vadduwm || bid == op_id::vmaxuw || bid == op_id::vminuw || bid == op_id::vmaxsw || bid == op_id::vminsw ||
        bid == op_id::vslw || bid == op_id::vsrw || bid == op_id::vsraw || bid == op_id::vmrghw || bid == op_id::vmrglw) {
        uses_vec = true;
        const MIR_reg_t x = vget(va), y = vget(vb);
        MIR_reg_t r;
        if (bid == op_id::vadduwm) r = v2(NE(add_4s(0, 0, 0)), x, y);
        else if (bid == op_id::vmaxuw) r = v2(NE(umax_4s(0, 0, 0)), x, y);
        else if (bid == op_id::vminuw) r = v2(NE(umin_4s(0, 0, 0)), x, y);
        else if (bid == op_id::vmaxsw) r = v2(NE(smax_4s(0, 0, 0)), x, y);
        else if (bid == op_id::vminsw) r = v2(NE(smin_4s(0, 0, 0)), x, y);
        else if (bid == op_id::vmrghw) r = v2(NE(zip1_4s(0, 0, 0)), x, y);
        else if (bid == op_id::vmrglw) r = v2(NE(zip2_4s(0, 0, 0)), x, y);
        else {
            // By each word of vB modulo 32: its low five bits, negated for the right shifts.
            MIR_reg_t n = v2(NE(and_16b(0, 0, 0)), y, vdup32(K(31)));
            if (bid != op_id::vslw) n = v1(NE(neg_4s(0, 0)), n);
            r = bid == op_id::vsraw ? v2(NE(sshl_4s(0, 0, 0)), x, n) : v2(NE(ushl_4s(0, 0, 0)), x, n);
        }
        vset(d, r);
        return result::done;
    }
    // vpermwi128: word i of vD is word (PERM >> (6 - 2i)) & 3 of vB: a tbl with constant indices.
    if (id == op_id::vpermwi128) {
        uses_vec = true;
        const u32 perm = ((op >> 16) & 31) | (((op >> 6) & 7) << 5);
        u64 half[2] = {0, 0};
        for (u32 i = 0; i < 4; ++i) {
            const u32 w = (perm >> (6 - 2 * i)) & 3;
            for (u32 k = 0; k < 4; ++k) half[i / 2] |= static_cast<u64>(4 * w + k) << (8 * (4 * (i % 2) + k));
        }
        vset(d, v2(NE(tbl_16b(0, 0, 0)), vget(vb), vconst(half[0], half[1])));
        return result::done;
    }
    // vperm: byte i of vD is byte (vC's byte i & 31) of vA then vB, big-endian. The direct tier's
    // tbl2 needs its two table registers consecutive, which MIR does not promise: two tbls, vA's by
    // the index and vB's by the index - 16 (each out of range gives 0 where the other's is in), ORed.
    // vperm128 (VX128_2): the same, vC in bits 6-8 (v0-v7).
    if (bid == op_id::vperm) {
        uses_vec = true;
        const u32 vc = v128 ? (op >> 6) & 7 : (op >> 6) & 31;
        const MIR_reg_t idx = v2(NE(and_16b(0, 0, 0)), rev32(vget(vc)), vdup8(K(31)));
        const MIR_reg_t from_a = v2(NE(tbl_16b(0, 0, 0)), rev32(vget(va)), idx);
        const MIR_reg_t from_b = v2(NE(tbl_16b(0, 0, 0)), rev32(vget(vb)), v2(NE(v3(buffer::V_SUB, 0, 0, 0, 0)), idx, vdup8(K(16))));
        vset(d, rev32(v2(NE(orr_16b(0, 0, 0)), from_a, from_b)));
        return result::done;
    }
    // vslo/vsro: vA shifted by whole octets, (vB's byte 15 >> 3) & 15 of them, zeros in: a tbl of the
    // big-endian bytes with indices i + n or i - n (those out of range the zeros).
    if (bid == op_id::vslo || bid == op_id::vsro) {
        uses_vec = true;
        MIR_reg_t n = op3(MIR_AND, R(op3(MIR_URSH, R(vtoi(NE(umov_s3(0, 0)), vget(vb))), K(3))), K(15));
        if (bid == op_id::vsro) n = op2(MIR_NEG, R(n));
        const MIR_reg_t idx = v2(NE(add_16b(0, 0, 0)), vconst(0x0706050403020100ull, 0x0f0e0d0c0b0a0908ull), vdup8(R(n)));
        vset(d, rev32(v2(NE(tbl_16b(0, 0, 0)), rev32(vget(va)), idx)));
        return result::done;
    }
    // vrlimi128: vB rotated left by z words, the words IMM selects (bit 3 word 0 ... bit 0 word 3)
    // put into vD.
    if (id == op_id::vrlimi128) {
        uses_vec = true;
        const u32 mask = (op >> 16) & 15, z = (op >> 6) & 3;
        MIR_reg_t b = vget(vb);
        if (z) b = v2(NE(ext_16b(0, 0, 0, 4 * z)), b, b);
        u64 lo = 0, hi = 0;
        if (mask & 8) lo |= 0xffffffffull;
        if (mask & 4) lo |= 0xffffffff00000000ull;
        if (mask & 2) hi |= 0xffffffffull;
        if (mask & 1) hi |= 0xffffffff00000000ull;
        vset(d, v2t(NE(bsl_16b(0, 0, 0)), vconst(lo, hi), b, vget(d)));
        return result::done;
    }
    // ---- The rest, ported with numbered slots (the direct tier's scratch numbers) ----
    // x.q[n] is slot n's current value; each op gives its destination slot a new MIR value, so a
    // sequence reads as the direct tier's. The *t forms read their destination (bsl, ins, xtn2,
    // fmla).
    struct slots {
        front &c;
        MIR_reg_t q[32]{};
        void o1(u32 e, u32 dd, u32 n) { q[dd] = c.v1(e, q[n]); }
        void o2(u32 e, u32 dd, u32 n, u32 m) { q[dd] = c.v2(e, q[n], q[m]); }
        void o1t(u32 e, u32 dd, u32 n) { q[dd] = c.v1t(e, q[dd], q[n]); }
        void o2t(u32 e, u32 dd, u32 n, u32 m) { q[dd] = c.v2t(e, q[dd], q[n], q[m]); }
        void o0(u32 e, u32 dd) { q[dd] = c.v0(e); }
        void splat(u32 dd, u32 value) { q[dd] = c.vdup32(c.KU(value)); }
    } x{*this};
    // A denormal lane to a zero of its sign (slots 28-31 scratch: 30 the exponent mask, 31 the sign).
    const auto flush = [&](u32 r) {
        x.splat(30, 0x7f800000u);
        x.splat(31, 0x80000000u);
        x.o2(NE(and_16b(0, 0, 0)), 29, r, 30);
        x.o1(NE(cmeq0_4s(0, 0)), 29, 29);
        x.o2(NE(and_16b(0, 0, 0)), 28, r, 31);
        x.o2t(NE(bsl_16b(0, 0, 0)), 29, 28, r);
        x.q[r] = x.q[29];
    };
    // VMX arithmetic rounds to nearest whatever FPSCR[RN] says: around it, the FPCR's mode cleared
    // where the chain runs another (and put back after).
    MIR_reg_t fpcr_kept{}, fpcr_mode{};
    const auto nearest_begin = [&] {
        fpcr_kept = T();
        put(MIR_new_insn(ctx, MIR_FPCTL, R(fpcr_kept)));
        fpcr_mode = op3(MIR_AND, R(fpcr_kept), KU(HOST_RMODE));
        const MIR_label_t skip = label();
        br3(MIR_BEQ, skip, R(fpcr_mode), K(0));
        put(MIR_new_insn(ctx, MIR_FPCTLSET, R(op3(MIR_AND, R(fpcr_kept), KU(~HOST_RMODE)))));
        bind(skip);
    };
    const auto nearest_end = [&] {
        const MIR_label_t skip = label();
        br3(MIR_BEQ, skip, R(fpcr_mode), K(0));
        put(MIR_new_insn(ctx, MIR_FPCTLSET, R(fpcr_kept)));
        bind(skip);
    };
    // Floating point (ppc_vmx.cpp's fp2/fp3 and the dot products), in non-Java mode: a denormal
    // input or result a zero of its sign (lane masks, after rounding, as the C code decides). The
    // multiply-adds round the product to single before adding.
    {
        enum { none, ADD, SUB, MUL, MADD, NMSUB, MSUM3, MSUM4, RECIP, RSQRT } k = none;
        u32 xa = va, ya = vb, za = vb;
        const u32 vc = (op >> 6) & 31;
        if (bid == op_id::vaddfp) k = ADD;
        else if (bid == op_id::vsubfp) k = SUB;
        else if (id == op_id::vmulfp128) k = MUL;
        else if (id == op_id::vmaddfp) k = MADD, xa = va, ya = vc, za = vb;
        else if (id == op_id::vnmsubfp) k = NMSUB, xa = va, ya = vc, za = vb;
        else if (id == op_id::vmaddfp128) k = MADD, xa = va, ya = vb, za = d;
        else if (id == op_id::vmaddcfp128) k = MADD, xa = va, ya = d, za = vb;
        else if (id == op_id::vnmsubfp128) k = NMSUB, xa = va, ya = vb, za = d;
        else if (id == op_id::vmsum3fp128) k = MSUM3;
        else if (id == op_id::vmsum4fp128) k = MSUM4;
        else if (bid == op_id::vrefp) k = RECIP, xa = vb, ya = vb;
        else if (bid == op_id::vrsqrtefp) k = RSQRT, xa = vb, ya = vb;
        if (k != none) {
            uses_vec = true;
            x.q[0] = vget(xa);
            x.q[1] = vget(ya);
            if (k == MADD || k == NMSUB) x.q[3] = vget(za);
            flush(0);
            flush(1);
            if (k == MADD || k == NMSUB) flush(3);
            nearest_begin();
            if (k == RECIP || k == RSQRT) {
                if (k == RSQRT) x.o1(NE(fsqrt_4s(0, 0)), 0, 0);
                x.o0(NE(fmov_4s_one(0)), 2);
                x.o2(NE(fdiv_4s(0, 0, 0)), 2, 2, 0);
            } else if (k == ADD) x.o2(NE(fadd_4s(0, 0, 0)), 2, 0, 1);
            else if (k == SUB) x.o2(NE(fsub_4s(0, 0, 0)), 2, 0, 1);
            else if (k == MUL) x.o2(NE(fmul_4s(0, 0, 0)), 2, 0, 1);
            else if (k == MADD || k == NMSUB) {
                x.o2(NE(fmul_4s(0, 0, 0)), 2, 0, 1);
                if (k == MADD) x.o2(NE(fadd_4s(0, 0, 0)), 2, 2, 3);
                else {
                    x.o1(NE(fneg_4s(0, 0)), 3, 3);
                    x.o2(NE(fadd_4s(0, 0, 0)), 2, 2, 3);
                    x.o1(NE(fneg_4s(0, 0)), 2, 2);
                }
            } else {
                // Each product flushed, a three-term sum's fourth +0; (p0 + p1) + (p2 + p3) splatted.
                x.o2(NE(fmul_4s(0, 0, 0)), 2, 0, 1);
                flush(2);
                if (k == MSUM3) x.q[2] = vfromit(NE(ins_s3(0, 0)), x.q[2], K(0));
                x.o2(NE(faddp_4s(0, 0, 0)), 2, 2, 2);
                x.o2(NE(faddp_4s(0, 0, 0)), 2, 2, 2);
                x.o1(NE(dup_4s_lane(0, 0, 0)), 2, 2);
            }
            nearest_end();
            flush(2);
            vset(d, x.q[2]);
            return result::done;
        }
    }
    // Float compares (each input flushed; NaN compares false), with the record form's CR6.
    if (bid == op_id::vcmpeqfp || bid == op_id::vcmpgefp || bid == op_id::vcmpgtfp) {
        uses_vec = true;
        x.q[0] = vget(va);
        x.q[1] = vget(vb);
        flush(0);
        flush(1);
        if (bid == op_id::vcmpeqfp) x.o2(NE(fcmeq_4s(0, 0, 0)), 2, 0, 1);
        else if (bid == op_id::vcmpgefp) x.o2(NE(fcmge_4s(0, 0, 0)), 2, 0, 1);
        else x.o2(NE(fcmgt_4s(0, 0, 0)), 2, 0, 1);
        vset(d, x.q[2]);
        if (op & (v128 ? 0x40u : 0x400u)) record_cr6(x.q[2]);
        return result::done;
    }
    // vrfin/vrfiz/vrfip/vrfim: each input's denormal a zero of its sign; no result is a denormal.
    if (bid == op_id::vrfin || bid == op_id::vrfiz || bid == op_id::vrfip || bid == op_id::vrfim) {
        uses_vec = true;
        x.q[0] = vget(vb);
        flush(0);
        const char m = base[4];
        if (m == 'n') x.o1(NE(frintn_4s(0, 0)), 2, 0);
        else if (m == 'z') x.o1(NE(frintz_4s(0, 0)), 2, 0);
        else if (m == 'p') x.o1(NE(frintp_4s(0, 0)), 2, 0);
        else x.o1(NE(frintm_4s(0, 0)), 2, 0);
        vset(d, x.q[2]);
        return result::done;
    }
    // vmaxfp/vminfp: each input's denormal a zero of its sign; a NaN operand gives that NaN quieted,
    // vA's first; +0 above -0 (the host's fmax and fmin for the rest).
    if (bid == op_id::vmaxfp || bid == op_id::vminfp) {
        uses_vec = true;
        x.q[0] = vget(va);
        x.q[1] = vget(vb);
        flush(0);
        flush(1);
        if (bid == op_id::vmaxfp) x.o2(NE(fmax_4s(0, 0, 0)), 2, 0, 1);
        else x.o2(NE(fmin_4s(0, 0, 0)), 2, 0, 1);
        x.o0(NE(movi_4s(0, 0x40, 16)), 5); // the quiet bit
        x.o2(NE(fcmeq_4s(0, 0, 0)), 3, 1, 1);
        x.o2(NE(orr_16b(0, 0, 0)), 4, 1, 5);
        x.o2t(NE(bsl_16b(0, 0, 0)), 3, 2, 4);
        x.o2(NE(fcmeq_4s(0, 0, 0)), 2, 0, 0);
        x.o2(NE(orr_16b(0, 0, 0)), 4, 0, 5);
        x.o2t(NE(bsl_16b(0, 0, 0)), 2, 3, 4);
        vset(d, x.q[2]);
        return result::done;
    }
    // vexptefp and vlogefp (and their VMX128 forms): ppc_vmx.cpp's estimate_exp2 and estimate_log2,
    // operation for operation: the inputs flushed, the polynomials' multiply-adds fused (fmla), the
    // special lanes chosen by masks, the result flushed.
    if (bid == op_id::vexptefp || bid == op_id::vlogefp) {
        uses_vec = true;
        const auto horner = [&](u32 q, u32 t, u32 c, std::initializer_list<u32> coefficients) {
            for (u32 kk : coefficients) {
                x.splat(c, kk);
                x.o2t(NE(fmla_4s(0, 0, 0)), c, q, t);
                std::swap(q, c);
            }
            return q;
        };
        const auto fbits = [](float f) { return std::bit_cast<u32>(f); };
        x.q[0] = vget(vb);
        flush(0);
        nearest_begin();
        u32 r;
        if (bid == op_id::vexptefp) {
            x.splat(6, fbits(0.5f));
            x.o2(NE(fadd_4s(0, 0, 0)), 1, 0, 6);
            x.o1(NE(frintm_4s(0, 0)), 1, 1); // n
            x.o2(NE(fsub_4s(0, 0, 0)), 2, 0, 1); // f
            x.splat(3, fbits(1.535336188319500E-4f));
            const u32 q = horner(3, 2, 4, {fbits(1.339887440266574E-3f), fbits(9.618437357674640E-3f), fbits(5.550332471162809E-2f),
                                           fbits(2.402264791363012E-1f), fbits(6.931472028550421E-1f), fbits(1.0f)});
            x.o1(NE(fcvtzs_4s(0, 0)), 1, 1);
            x.o1(NE(shl_4s(0, 0, 23)), 1, 1);
            x.o2(NE(add_4s(0, 0, 0)), q, q, 1); // p's exponent plus n
            x.splat(5, fbits(128.0f));
            x.o2(NE(fcmge_4s(0, 0, 0)), 5, 0, 5);
            x.splat(6, 0x7f800000u);
            x.o2t(NE(bsl_16b(0, 0, 0)), 5, 6, q); // x >= 128: +inf
            x.splat(6, fbits(-126.0f));
            x.o2(NE(fcmgt_4s(0, 0, 0)), 6, 6, 0);
            x.o2(NE(bic_16b(0, 0, 0)), 5, 5, 6); // x < -126: +0
            r = 5;
        } else {
            x.o1(NE(ushr_4s(0, 0, 23)), 1, 0);
            x.splat(7, 0xff);
            x.o2(NE(and_16b(0, 0, 0)), 1, 1, 7);
            x.splat(7, 127);
            x.o2(NE(sub_4s(0, 0, 0)), 1, 1, 7); // e
            x.splat(7, 0x007fffffu);
            x.o2(NE(and_16b(0, 0, 0)), 2, 0, 7);
            x.splat(7, 0x3f800000u);
            x.o2(NE(orr_16b(0, 0, 0)), 2, 2, 7); // the mantissa in [1, 2)
            x.splat(7, 0x3fb504f3u);
            x.o2(NE(fcmgt_4s(0, 0, 0)), 3, 2, 7); // above sqrt(2): halved, e + 1
            x.splat(7, 0x00800000u);
            x.o2(NE(and_16b(0, 0, 0)), 4, 3, 7);
            x.o2(NE(sub_4s(0, 0, 0)), 2, 2, 4);
            x.o2(NE(sub_4s(0, 0, 0)), 1, 1, 3);
            x.o1(NE(scvtf_4s(0, 0)), 1, 1);
            x.splat(7, fbits(1.0f));
            x.o2(NE(fsub_4s(0, 0, 0)), 3, 2, 7); // t
            x.o2(NE(fmul_4s(0, 0, 0)), 4, 3, 3); // z
            x.splat(5, fbits(7.0376836292E-2f));
            const u32 q = horner(5, 3, 6, {fbits(-1.1514610310E-1f), fbits(1.1676998740E-1f), fbits(-1.2420140846E-1f), fbits(1.4249322787E-1f),
                                           fbits(-1.6668057665E-1f), fbits(2.0000714765E-1f), fbits(-2.4999993993E-1f),
                                           fbits(3.3333331174E-1f)});
            x.o2(NE(fmul_4s(0, 0, 0)), q, 4, q); // z * q
            x.o2(NE(fmul_4s(0, 0, 0)), q, 3, q); // y = t * (z * q)
            x.splat(7, fbits(-0.5f));
            x.o2t(NE(fmla_4s(0, 0, 0)), q, 4, 7); // y + z * -0.5
            x.splat(7, fbits(0.44269504088896340736f));
            x.o2(NE(fmul_4s(0, 0, 0)), 8, q, 7); // w = y * LOG2EA
            x.o2t(NE(fmla_4s(0, 0, 0)), 8, 3, 7); // w + t * LOG2EA
            x.o2(NE(fadd_4s(0, 0, 0)), 8, 8, q);
            x.o2(NE(fadd_4s(0, 0, 0)), 8, 8, 3);
            x.o2(NE(fadd_4s(0, 0, 0)), 8, 8, 1); // + e
            x.splat(6, 0x7f800000u);
            x.o2(NE(fcmeq_4s(0, 0, 0)), 5, 0, 6);
            x.o2t(NE(bsl_16b(0, 0, 0)), 5, 6, 8); // +inf: +inf
            x.o0(NE(movi_4s(0, 0, 0)), 7);
            x.o2(NE(fcmeq_4s(0, 0, 0)), 6, 0, 7);
            x.splat(4, 0xff800000u);
            x.o2t(NE(bsl_16b(0, 0, 0)), 6, 4, 5); // a zero: -inf
            x.o2(NE(fcmgt_4s(0, 0, 0)), 5, 7, 0);
            x.splat(4, 0x7fc00000u);
            x.o2t(NE(bsl_16b(0, 0, 0)), 5, 4, 6); // below zero: the default NaN
            r = 5;
        }
        // A NaN: itself, quieted.
        x.o2(NE(fcmeq_4s(0, 0, 0)), 6, 0, 0);
        x.splat(7, 0x00400000u);
        x.o2(NE(orr_16b(0, 0, 0)), 7, 0, 7);
        x.o2t(NE(bsl_16b(0, 0, 0)), 6, r, 7);
        nearest_end();
        flush(6);
        vset(d, x.q[6]);
        return result::done;
    }
    // vctsxs/vctuxs: floats times 2^UIMM to words, toward zero, saturating, NaN 0. VSCR[SAT] where an
    // element saturated, judged on the input against the bounds scaled down.
    if (!v128 && (id == op_id::vctsxs || id == op_id::vctuxs) && L.vscr) {
        uses_vec = true;
        const bool sign = id == op_id::vctsxs;
        const u32 sc = (op >> 16) & 31;
        x.q[0] = vget(vb);
        x.o1(NE(fcvtz_4s(0, 0, sign, sc)), 1, 0);
        const auto pow2 = [](i32 ex) { return static_cast<u32>(127 + ex) << 23; };
        x.splat(2, pow2(sign ? 31 - static_cast<i32>(sc) : 32 - static_cast<i32>(sc)));
        x.o2(NE(fcmge_4s(0, 0, 0)), 2, 0, 2); // x >= the upper bound
        x.splat(3, (sign ? pow2(31 - static_cast<i32>(sc)) : pow2(-static_cast<i32>(sc))) | 0x80000000u);
        if (sign) x.o2(NE(fcmgt_4s(0, 0, 0)), 3, 3, 0); // x < -2^(31-s)
        else x.o2(NE(fcmge_4s(0, 0, 0)), 3, 3, 0);      // x <= -2^-s
        x.o2(NE(orr_16b(0, 0, 0)), 2, 2, 3);
        sat_if_any(x.q[2]);
        vset(d, x.q[1]); // after vB's last read (vD may be vB)
        return result::done;
    }
    // vcfsx/vcfux, and VMX128's vcsxwfp128/vcuxwfp128: words to floats scaled by 2^-UIMM.
    if ((!v128 && (id == op_id::vcfsx || id == op_id::vcfux)) || id == op_id::vcsxwfp128 || id == op_id::vcuxwfp128) {
        uses_vec = true;
        x.q[0] = vget(vb);
        nearest_begin();
        x.o1(NE(cvtf_4s(0, 0, id == op_id::vcfsx || id == op_id::vcsxwfp128, (op >> 16) & 31)), 1, 0);
        nearest_end();
        vset(d, x.q[1]);
        return result::done;
    }
    // Element-order ops: rev32 turns the storage into element order and back.
    if (!v128) {
        if (id == op_id::vupkhsh || id == op_id::vupklsh || id == op_id::vupkhsb || id == op_id::vupklsb) {
            uses_vec = true;
            const bool low = name[4] == 'l', bytes = name.back() == 'b';
            x.q[0] = vget(vb);
            if (bytes) {
                x.q[0] = rev32(x.q[0]);
                if (low) x.o1(NE(sxtl2_8h(0, 0)), 1, 0);
                else x.o1(NE(sxtl_8h(0, 0)), 1, 0);
                x.o1(NE(rev32_8h(0, 0)), 1, 1);
            } else {
                x.o1(NE(rev32_8h(0, 0)), 0, 0);
                if (low) x.o1(NE(sxtl2_4s(0, 0)), 1, 0);
                else x.o1(NE(sxtl_4s(0, 0)), 1, 0);
            }
            vset(d, x.q[1]);
            return result::done;
        }
        if (id == op_id::vpkuwum || id == op_id::vpkuhum) {
            uses_vec = true;
            x.q[0] = vget(va);
            x.q[1] = vget(vb);
            if (id == op_id::vpkuwum) {
                x.o1(NE(xtn_4h(0, 0)), 2, 0);
                x.o1t(NE(xtn2_8h(0, 0)), 2, 1);
                x.o1(NE(rev32_8h(0, 0)), 2, 2);
            } else {
                x.o1(NE(rev32_8h(0, 0)), 0, 0);
                x.o1(NE(rev32_8h(0, 0)), 1, 1);
                x.o1(NE(xtn_8b(0, 0)), 2, 0);
                x.o1t(NE(xtn2_16b(0, 0)), 2, 1);
                x.q[2] = rev32(x.q[2]);
            }
            vset(d, x.q[2]);
            return result::done;
        }
        if (id == op_id::vsplth || id == op_id::vspltb) {
            uses_vec = true;
            const u32 element = (op >> 16) & 31;
            if (id == op_id::vsplth) vset(d, v1(NE(dup_8h_lane(0, 0, (element & 7) ^ 1)), vget(vb)));
            else vset(d, v1(NE(dup_16b_lane(0, 0, (element & 15) ^ 3)), vget(vb)));
            return result::done;
        }
        if (id == op_id::vspltish || id == op_id::vspltisb) {
            uses_vec = true;
            const i32 imm = static_cast<i32>(((op >> 16) & 31) << 27) >> 27;
            const MIR_op_t v = KU(static_cast<u32>(imm));
            vset(d, id == op_id::vspltish ? vdup16(v) : vdup8(v));
            return result::done;
        }
    }
    // vpkswss: words to halfwords with signed saturation, vA's then vB's (element i at lane i ^ 1);
    // VSCR[SAT] where any narrowed value differs from its word.
    if (bid == op_id::vpkswss) {
        if (!L.vscr) return result::end_before;
        uses_vec = true;
        x.q[0] = vget(va);
        x.q[1] = vget(vb);
        x.o1(NE(sqxtn_4h(0, 0)), 2, 0);
        x.o1t(NE(sqxtn2_8h(0, 0)), 2, 1);
        x.o1(NE(sxtl_4s(0, 0)), 3, 2);
        x.o1(NE(sxtl2_4s(0, 0)), 4, 2);
        x.o2(NE(v3(buffer::V_CMEQ, 2, 0, 0, 0)), 3, 3, 0);
        x.o2(NE(v3(buffer::V_CMEQ, 2, 0, 0, 0)), 4, 4, 1);
        x.o2(NE(and_16b(0, 0, 0)), 3, 3, 4);
        sat_if_any(v1(NE(not_16b(0, 0)), x.q[3]));
        x.o1(NE(rev32_8h(0, 0)), 2, 2);
        vset(d, x.q[2]);
        return result::done;
    }
    // vsl/vsr: the whole register, one big-endian 128-bit number, shifted left or right by vB's
    // byte 15's low three bits, in two general registers.
    if (!v128 && (id == op_id::vsl || id == op_id::vsr)) {
        uses_vec = true;
        const MIR_reg_t ordered = rev32(vget(va)); // bytes in element order
        const MIR_reg_t hi = op2(MIR_BSWAP64, R(vtoi(NE(fmov_x_d(0, 0)), ordered)));  // bytes 0-7
        const MIR_reg_t lo = op2(MIR_BSWAP64, R(vtoi(NE(umov_d1(0, 0)), ordered)));   // bytes 8-15
        const MIR_reg_t n = op3(MIR_AND, R(vtoi(NE(umov_s3(0, 0)), vget(vb))), K(7));
        const MIR_reg_t back = op3(MIR_SUB, K(64), R(n));
        // The bits that cross the halves: none where n is 0 (a shift by 64 is not one).
        const MIR_reg_t cross_mask = op2(MIR_NEG, R(op3(MIR_NE, R(n), K(0))));
        MIR_reg_t h, l;
        if (id == op_id::vsl) {
            const MIR_reg_t cross = op3(MIR_AND, R(op3(MIR_URSH, R(lo), R(back))), R(cross_mask));
            h = op3(MIR_OR, R(op3(MIR_LSH, R(hi), R(n))), R(cross));
            l = op3(MIR_LSH, R(lo), R(n));
        } else {
            const MIR_reg_t cross = op3(MIR_AND, R(op3(MIR_LSH, R(hi), R(back))), R(cross_mask));
            l = op3(MIR_OR, R(op3(MIR_URSH, R(lo), R(n))), R(cross));
            h = op3(MIR_URSH, R(hi), R(n));
        }
        const MIR_reg_t q = vfromit(NE(ins_d1(0, 0)), vfromi(NE(fmov_d_x(0, 0)), R(op2(MIR_BSWAP64, R(h)))), R(op2(MIR_BSWAP64, R(l))));
        vset(d, rev32(q));
        return result::done;
    }
    // stvewx/stvehx: the word (halfword) of vS the address names, at the address aligned to 4 (2):
    // word i of 4 is its d half i >> 1, shifted by 32 where i is odd; halfword h is lane h ^ 1 of 8.
    if (bid == op_id::stvewx || id == op_id::stvehx) {
        uses_vec = true;
        const bool word = bid == op_id::stvewx;
        const MIR_reg_t ea = ea_of();
        const MIR_reg_t off = op3(MIR_AND, R(window_offset(ea)), KU(word ? ~3ull : ~1ull));
        const MIR_reg_t v = vget(d);
        const MIR_reg_t d0 = vtoi(NE(fmov_x_d(0, 0)), v), d1 = vtoi(NE(umov_d1(0, 0)), v);
        // The half: d1 where ea & 8.
        const MIR_reg_t pick = op2(MIR_NEG, R(op3(MIR_NE, R(op3(MIR_AND, R(ea), K(8))), K(0))));
        const MIR_reg_t half = op3(MIR_OR, R(op3(MIR_AND, R(d1), R(pick))), R(op3(MIR_AND, R(d0), R(op3(MIR_XOR, R(pick), K(-1))))));
        MIR_reg_t shift;
        if (word) shift = op3(MIR_LSH, R(op3(MIR_AND, R(ea), K(4))), K(3));
        else shift = op3(MIR_LSH, R(op3(MIR_XOR, R(op3(MIR_AND, R(op3(MIR_URSH, R(ea), K(1))), K(3))), K(1))), K(4));
        const MIR_reg_t value = op2(word ? MIR_BSWAP32 : MIR_BSWAP16, R(op3(MIR_URSH, R(half), R(shift))));
        const u32 id_ = site(index);
        I2(MIR_MOV, marked(MIR_new_mem_op(ctx, word ? MIR_T_U32 : MIR_T_U16, 0, win, off, 1), id_), R(value));
        keep_alive(id_);
        return result::done;
    }
    // stvlx/stvrx (ppc_vmx.cpp): vS's bytes from its start to the end of the address's quadword
    // (stvlx), or its last sh bytes (sh = ea & 15; none where 0) from the quadword's start (stvrx):
    // stores of 16, 8, 4, 2 and 1 bytes by the count's bits, never a byte outside them, each its
    // own site. All in one quadword: the first store faults where any would.
    if (bid == op_id::stvlx || bid == op_id::stvlxl || bid == op_id::stvrx || bid == op_id::stvrxl) {
        uses_vec = true;
        const MIR_reg_t ea = ea_of();
        const MIR_reg_t sh = op3(MIR_AND, R(ea), K(15));
        MIR_reg_t bytes = rev32(vget(d)); // its bytes in order
        MIR_reg_t at, count;
        if (base[3] == 'r') {
            // The count sh; the bytes from 16 - sh on to the front (a tbl by i + 16 - sh).
            at = op3(MIR_ADD, R(win), R(quad_offset(ea)));
            count = sh;
            const MIR_reg_t idx = v2(NE(add_16b(0, 0, 0)), vconst(0x0706050403020100ull, 0x0f0e0d0c0b0a0908ull),
                                     vdup8(R(op3(MIR_SUB, K(16), R(sh)))));
            bytes = v2(NE(tbl_16b(0, 0, 0)), bytes, idx);
        } else {
            at = op3(MIR_ADD, R(win), R(window_offset(ea)));
            count = op3(MIR_SUB, K(16), R(sh));
        }
        const MIR_label_t done = label(), not16 = label();
        br3(MIR_BEQ, not16, R(op3(MIR_AND, R(count), K(16))), K(0));
        {
            const u32 id_ = site(index);
            I2(MIR_VMOV, marked(VM(0, at), id_), R(bytes));
            keep_alive(id_);
            jmp(done);
        }
        bind(not16);
        MIR_reg_t lo = vtoi(NE(fmov_x_d(0, 0)), bytes);
        const MIR_reg_t hi = vtoi(NE(umov_d1(0, 0)), bytes);
        MIR_reg_t p = op2(MIR_MOV, R(at));
        for (u32 size : {8u, 4u, 2u, 1u}) {
            const MIR_label_t skip = label();
            br3(MIR_BEQ, skip, R(op3(MIR_AND, R(count), K(size))), K(0));
            const MIR_type_t ty = size == 8 ? MIR_T_I64 : size == 4 ? MIR_T_U32 : size == 2 ? MIR_T_U16 : MIR_T_U8;
            const u32 id_ = site(index);
            I2(MIR_MOV, marked(M(ty, 0, p), id_), R(lo));
            keep_alive(id_);
            if (size > 1) {
                I3(MIR_ADD, R(p), R(p), K(size));
                if (size == 8) I2(MIR_MOV, R(lo), R(hi));
                else I3(MIR_URSH, R(lo), R(lo), K(8 * size));
            }
            bind(skip);
        }
        bind(done);
        return result::done;
    }
    // vupkd3d128 (ppc_vmx.cpp's unpack_d3d), its Direct3D type in IMM's high three bits: D3DCOLOR,
    // NORMSHORT2/4 and FLOAT16_2/4 (the packed 10- and 20-bit formats are the interpreter's).
    if (id == op_id::vupkd3d128) {
        const u32 type = ((op >> 16) & 31) >> 2;
        if (type != 0 && type != 1 && type != 3 && type != 4 && type != 5) return result::end_before;
        uses_vec = true;
        x.q[0] = vget(vb);
        // The two-field forms' words 2 and 3: 0 and 1.0f, under the fields (ext with [0, 1.0f]).
        const auto two_fields = [&](u32 r) {
            x.q[6] = vfromi(NE(fmov_d_x(0, 0)), KU(0x3f80000000000000ull));
            x.o2(NE(ext_16b(0, 0, 0, 8)), r, r, 6);
        };
        if (type == 0) {
            // D3DCOLOR: word 3's bytes (16-23, 8-15, 0-7, 24-31) each the low byte of a word, | 1.0f.
            x.q[1] = vconst(0xFFFFFF0DFFFFFF0Eull, 0xFFFFFF0FFFFFFF0Cull);
            x.o2(NE(tbl_16b(0, 0, 0)), 2, 0, 1);
            x.o0(NE(fmov_4s_one(0)), 3);
            x.o2(NE(orr_16b(0, 0, 0)), 3, 2, 3);
        } else if (type == 1 || type == 4) {
            // NORMSHORT: 3.0f's bits plus each halfword sign-extended; -32768 a quiet NaN.
            x.o1(NE(rev32_8h(0, 0)), 1, 0);
            x.o1(NE(sxtl2_4s(0, 0)), 1, 1);
            x.o0(NE(fmov_4s_imm(0, 0x08)), 2); // 3.0f
            x.o2(NE(add_4s(0, 0, 0)), 3, 1, 2);
            x.splat(4, 0xFFFF8000u);
            x.o2(NE(v3(buffer::V_CMEQ, 2, 0, 0, 0)), 4, 1, 4);
            x.splat(5, 0x7fc00000u);
            x.o2t(NE(bsl_16b(0, 0, 0)), 4, 5, 3);
            if (type == 1) two_fields(4);
            x.q[3] = x.q[4];
        } else {
            // FLOAT16 (from_half, in integers): m = (h & 0x7fff) << 13; a normal's m + (112 << 23), an
            // infinity's or NaN's that plus as much again, a denormal's (m + (113 << 23)) as a float
            // less 2^-14 (exact); the sign over it.
            x.o1(NE(rev32_8h(0, 0)), 1, 0);
            x.o1(NE(uxtl2_4s(0, 0)), 1, 1);       // h
            x.o1(NE(shl_4s(0, 0, 17)), 2, 1);
            x.o1(NE(ushr_4s(0, 0, 4)), 2, 2);     // m
            x.o1(NE(ushr_4s(0, 0, 23)), 3, 2);    // the exponent field
            x.o1(NE(ushr_4s(0, 0, 15)), 4, 1);
            x.o1(NE(shl_4s(0, 0, 31)), 4, 4);     // the sign
            x.o0(NE(movi_4s(0, 0x38, 24)), 5);    // 112 << 23
            x.o2(NE(add_4s(0, 0, 0)), 6, 2, 5);   // a normal's
            x.o0(NE(movi_4s(0, 31, 0)), 7);
            x.o2(NE(v3(buffer::V_CMEQ, 2, 0, 0, 0)), 7, 3, 7);
            x.o2(NE(and_16b(0, 0, 0)), 7, 7, 5);
            x.o2(NE(add_4s(0, 0, 0)), 6, 6, 7);   // an infinity's or NaN's
            x.o0(NE(movi_4s(0, 0x80, 16)), 7);    // 1 << 23
            x.o2(NE(add_4s(0, 0, 0)), 1, 6, 7);
            x.o2(NE(add_4s(0, 0, 0)), 5, 5, 7);   // 2^-14
            x.o2(NE(fsub_4s(0, 0, 0)), 1, 1, 5);  // a denormal's
            x.o1(NE(cmeq0_4s(0, 0)), 3, 3);
            x.o2t(NE(bsl_16b(0, 0, 0)), 3, 1, 6);
            x.o2(NE(orr_16b(0, 0, 0)), 3, 3, 4);
            if (type == 3) two_fields(3);
        }
        vset(d, x.q[3]);
        return result::done;
    }
    // vpkd3d128 (ppc_vmx.cpp's pack_d3d, place_d3d), its type in IMM's high three bits, its placement
    // in IMM's low two (pack) and bits 6-7 (shift): D3DCOLOR, NORMSHORT2/4 and FLOAT16_2/4 (the packed
    // 10- and 20-bit formats, and pack 0, are the interpreter's).
    if (id == op_id::vpkd3d128) {
        const u32 imm = (op >> 16) & 31, type = imm >> 2, pack = imm & 3, shift = (op >> 6) & 3;
        if ((type != 0 && type != 1 && type != 3 && type != 4 && type != 5) || pack == 0) return result::end_before;
        uses_vec = true;
        x.q[0] = vget(vb);
        if (type == 3 || type == 5) {
            // FLOAT16 (to_half): fcvtn with the FPCR rounding toward zero; halves (s0, s1, s2, s3) to
            // lanes (5, 4, 7, 6), or FLOAT16_2's two to (7, 6).
            const MIR_reg_t kept = T();
            put(MIR_new_insn(ctx, MIR_FPCTL, R(kept)));
            put(MIR_new_insn(ctx, MIR_FPCTLSET, R(op3(MIR_OR, R(kept), KU(HOST_RMODE)))));
            x.o1(NE(fcvtn_4h(0, 0)), 2, 0);
            put(MIR_new_insn(ctx, MIR_FPCTLSET, R(kept)));
            x.o1(NE(rev32_8h(0, 0)), 2, 2);
            x.o0(NE(movi_4s(0, 0, 0)), 1);
            x.o2(NE(ext_16b(0, 0, 0, type == 5 ? 8 : 4)), 2, 1, 2);
        } else {
            // The clamp (x86's maxps then minps): m = f > lo ? f : lo, then m < hi ? m : hi (a NaN lo);
            // each field the low bits of a lane, gathered by a tbl.
            const bool color = type == 0;
            x.splat(1, color ? 0x40400000u : 0x403f8001u);
            x.splat(2, color ? 0x404000ffu : 0x40407fffu);
            x.o2(NE(fcmgt_4s(0, 0, 0)), 3, 0, 1);
            x.o2t(NE(bsl_16b(0, 0, 0)), 3, 0, 1);
            x.o2(NE(fcmgt_4s(0, 0, 0)), 4, 2, 3);
            x.o2t(NE(bsl_16b(0, 0, 0)), 4, 3, 2);
            const u64 high = color ? 0x0C000408FFFFFFFFull : type == 4 ? 0x09080D0C01000504ull : 0x01000504FFFFFFFFull;
            x.q[1] = vconst(~0ull, high);
            x.o2(NE(tbl_16b(0, 0, 0)), 2, 4, 1);
        }
        // The placement: p's words 2 and 3 into vD's as Xenia's permutes put them.
        x.q[3] = vget(d);
        if (pack == 1) x.o1t(NE(ins_s_lane(0, 3 - shift, 0, 3)), 3, 2);
        else if (shift < 3) {
            x.o1t(NE(ins_s_lane(0, 2 - shift, 0, 2)), 3, 2);
            x.o1t(NE(ins_s_lane(0, 3 - shift, 0, 3)), 3, 2);
        } else if (pack == 2) x.o1t(NE(ins_s_lane(0, 0, 0, 3)), 3, 2);
        else x.o1t(NE(ins_s_lane(0, 3, 0, 2)), 3, 2);
        vset(d, x.q[3]);
        return result::done;
    }
    // vsldoi: bytes sh..sh+15 of vA then vB, big-endian: an ext between rev32s.
    if (bid == op_id::vsldoi) {
        uses_vec = true;
        const u32 sh = (op >> 6) & 15;
        vset(d, rev32(v2(NE(ext_16b(0, 0, 0, sh)), rev32(vget(va)), rev32(vget(vb)))));
        return result::done;
    }
    // A VMX op without an inline form that only computes (not a load or store, not mtvscr, not the
    // D3D packs): the interpreter's own handler called (rule 1: a call, not an exit), its operands
    // and result through the register file: every dirty register written back first, and each VR
    // MIR holds read again after (the handler writes vD, and may write VSCR and CR6).
    if (name[0] == 'v' && !name.starts_with("vpkd") && !name.starts_with("vupkd") && e->exec &&
        !test_env("XBOX360_JIT_NO_VMX_CALLS")) {
        uses_vec = true;
        // vD's variable made now (its load at the entry, before this): read again after the call.
        // One made later would load at the entry, before the handler wrote it.
        vget(d);
        write_back();
        dirty = 0, fdirty = 0, vdirty[0] = vdirty[1] = 0;
        call(reinterpret_cast<const void *>(&interpret_from_mir), {core_itself(), KU(op), KU(reinterpret_cast<u64>(e->exec))});
        for (u32 k = 0; k < 128; ++k)
            if (vrv[k]) I2(MIR_VMOV, R(vrv[k]), VM(L.vr + 16 * k, cpu));
        cmp[6].valid = false;
        return result::done;
    }
    return result::end_before;
}
#undef NE
