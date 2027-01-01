    // ---- VMX ----
    // A VR's word i is lane i; its byte i lies at i ^ 3 and its halfword i in lane i ^ 1. Ops on whole elements need no
    // more than that; the others work through byte shuffles that account for it.
    opnd vrm(u32 k) {
        if (s.vhost[k] == NOREG && !used_later(KEYS + k)) return touch(KEYS + k), opnd(v_at(k));
        return vuse(k);
    }
    mem rev32() { return a.k128(REV32_LO, REV32_HI); }
    void dup8(u8 x, u8 gpr) { a.vmovd_to(x, gpr), a.v38(0x78, x, 0, x); }
    // A byte shuffle's control: f(p) for each byte p.
    template<class F> mem control(F &&f) {
        u64 half[2]{};
        for (u32 p = 0; p < 16; ++p) half[p / 8] |= static_cast<u64>(static_cast<u8>(f(p))) << (8 * (p % 8));
        return a.k128(half[0], half[1]);
    }
    // CR6 of a vector compare's record form: 8 where every element is true, 2 where none is.
    void record_cr6(u8 x) {
        a.vex(1, 1, 0xd7, false, false, RAX, 0, x);
        a.mov_imm(RCX, 0), a.mov_imm(RDX, 8);
        a.alui(CMP, false, RAX, 0xffff);
        a.cmov(CC_E, false, RCX, RDX);
        a.mov_imm(RDX, 2);
        a.test(false, RAX, RAX);
        a.cmov(CC_E, false, RCX, RDX);
        a.store8(crf_at(6), RCX);
        s.cr[6] = {};
    }
    // VSCR[SAT] set where x and y differ (or, y none, where x has a bit set).
    void saturated(u8 x, u8 y = NOREG) {
        if (y != NOREG) {
            a.v3(1, 0x74, x, x, y);
            a.vex(1, 1, 0xd7, false, false, RAX, 0, x);
            a.alui(CMP, false, RAX, 0xffff);
        } else a.vex(1, 2, 0x17, false, false, x, 0, x); // vptest
        a.setcc(CC_NE, RAX);
        a.op(0, 0, 0x08, false, RAX, at(CPU, L.vscr), 0, true);
    }
    void vconstant(u32 k, u64 lo, u64 hi) {
        const u8 d = vdef(k);
        if (!lo && !hi) a.v3(0, 0x57, d, d, d);
        else if (!~lo && !~hi) a.v3(1, 0x76, d, d, d);
        else a.vload(d, a.k128(lo, hi));
    }
    result float_two(u32 code, u32 vd, u32 va, u32 vb) {
        uses_vec = true;
        vector_mode();
        const u8 x = vuse(va);
        const opnd y = vrm(vb);
        a.v3(0, code, vdef(vd), x, y);
        return result::done;
    }

    result vector(u32 op, const op_entry *e, u32 index) {
        const std::string_view name = e->name;
        if (name[0] != 'v' && !name.starts_with("lv") && !name.starts_with("stv")) return result::end_before;
        const op_id id = e->id;
        const bool v128 = vmx128(id);
        const op_id bid = vmx_base(id);
        const u32 vd = v128 ? (((op >> 21) & 31) | (((op >> 2) & 3) << 5)) : ((op >> 21) & 31);
        const u32 va = v128 ? (((op >> 16) & 31) | (((op >> 5) & 1) << 5) | (((op >> 10) & 1) << 6)) : ((op >> 16) & 31);
        const u32 vb = v128 ? (((op >> 11) & 31) | ((op & 3) << 5)) : ((op >> 11) & 31);
        const u32 ra = f_ra(op), rb = f_rb(op), imm5 = (op >> 16) & 31;
        const int base = ra ? static_cast<int>(ra) : -1, idx = static_cast<int>(rb);
        const bool records = op & (v128 ? 0x40u : 0x400u);
        constexpr u64 ONES = ~0ull;
        const auto fbits = [](float f) { return std::bit_cast<u32>(f); };
        // Bitwise and element-wise ops of one instruction.
        const auto two = [&](u32 map, u32 code, u32 x, u32 y) {
            uses_vec = true;
            const u8 p = vuse(x);
            const opnd q = vrm(y);
            a.vex(1, map, code, false, false, vdef(vd), p, q);
            return result::done;
        };
        const auto shuffle_words = [&](u32 x, u32 imm) {
            uses_vec = true;
            const opnd q = vrm(x);
            a.v3i(1, 0x70, vdef(vd), 0, q, imm);
            return result::done;
        };
        const auto shuffle_bytes = [&](u32 x, const mem &c) {
            uses_vec = true;
            const u8 p = vuse(x);
            a.v38(0x00, vdef(vd), p, c);
            return result::done;
        };

        switch (bid) {
            // ---- Loads and stores ----
            // (lvebx, lvehx and lvewx load the whole aligned quadword, as ppc_vmx.cpp.)
            case op_id::lvebx: case op_id::lvehx:
                if (v128) return result::end_before;
                [[fallthrough]];
            case op_id::lvx: case op_id::lvxl: case op_id::lvewx: {
                uses_vec = true;
                const mem m = window(base, idx, 0, 16);
                const u8 d = vpick(vd);
                note_site(index);
                a.vload(d, m);
                a.v38(0x00, d, d, rev32());
                vcommit(vd, d);
                return result::done;
            }
            case op_id::stvx: case op_id::stvxl: {
                uses_vec = true;
                const u8 x = vuse(vd);
                a.v38(0x00, 0, x, rev32());
                const mem m = window(base, idx, 0, 16);
                note_site(index);
                a.vstore(m, 0);
                return result::done;
            }
            // The permute control: bytes sh + i, or 16 - sh + i.
            case op_id::lvsl: case op_id::lvsr: {
                uses_vec = true;
                if (base >= 0) a.lea(false, RCX, at(use(ra), use(rb), 0, 0));
                else a.mov(false, RCX, use(rb));
                a.alui(AND, false, RCX, 15);
                if (bid == op_id::lvsr) a.neg(false, RCX), a.alui(ADD, false, RCX, 16);
                dup8(0, RCX);
                a.v3(1, 0xfc, vdef(vd), 0, rev32());
                return result::done;
            }
            // The quadword's bytes from the address on, at the left; or those before it, at the right; zeros elsewhere.
            case op_id::lvlx: case op_id::lvlxl: case op_id::lvrx: case op_id::lvrxl: {
                uses_vec = true;
                const bool left = bid == op_id::lvlx || bid == op_id::lvlxl;
                const mem m = window(base, idx, 0, 16, true);
                a.alui(ADD, false, RDX, left ? 0x70 : -16); // bit 7 set where the byte is outside: a zero
                dup8(1, RDX);
                a.v3(1, 0xfc, 1, 1, rev32());
                const u8 d = vpick(vd);
                note_site(index);
                a.vload(d, m);
                a.v38(0x00, d, d, u8{1});
                vcommit(vd, d);
                return result::done;
            }
            // The element the address names, at the address aligned to it.
            case op_id::stvewx: case op_id::stvehx: case op_id::stvebx: {
                if (v128 && bid != op_id::stvewx) return result::end_before;
                uses_vec = true;
                const u32 size = bid == op_id::stvewx ? 4 : bid == op_id::stvehx ? 2 : 1;
                const u8 x = vuse(vd);
                const mem m = window(base, idx, 0, size, true);
                a.vstore(slot(QUAD_SLOT), x);
                if (size == 4) a.alui(AND, false, RDX, 12);
                else if (size == 2) a.alui(AND, false, RDX, 14), a.alui(XOR, false, RDX, 2);
                else a.alui(XOR, false, RDX, 3);
                const mem element = at(RS, RDX, 0, static_cast<i32>(L.rs_spill + 8 * QUAD_SLOT));
                if (size == 4) a.mov(false, RAX, element);
                else if (size == 2) a.movzx16(RAX, element);
                else a.movzx8(RAX, element);
                note_site(index);
                if (size == 1) a.store8(m, RAX);
                else a.movbe_store(size, m, RAX);
                return result::done;
            }
            // vS's bytes from its start to the end of the address's quadword (stvlx), or its last sh bytes from the
            // quadword's start (stvrx, none where sh is 0): stores by the count's bits, never a byte outside them.
            case op_id::stvlx: case op_id::stvlxl: case op_id::stvrx: case op_id::stvrxl: {
                uses_vec = true;
                const bool left = bid == op_id::stvlx || bid == op_id::stvlxl;
                const u8 x = vuse(vd);
                const mem m = window(base, idx, 0, left ? 1 : 16, true);
                host_address(RCX, m);
                if (left) {
                    a.v38(0x00, 0, x, rev32());
                    a.neg(false, RDX), a.alui(ADD, false, RDX, 16);
                } else {
                    a.mov(false, RAX, RDX), a.neg(false, RAX), a.alui(ADD, false, RAX, 16);
                    dup8(1, RAX);
                    a.v3(1, 0xfc, 1, 1, control([](u32 p) { return p; }));
                    a.v3(1, 0xef, 1, 1, a.k8(3));
                    a.v38(0x00, 0, x, u8{1});
                }
                u32 done = 0;
                if (left) {
                    a.testi(false, RDX, 16);
                    const u32 less = a.jcc8(CC_E);
                    note_site(index);
                    a.vstore(at(RCX), 0);
                    done = a.jmp8();
                    a.bind8(less);
                }
                for (u32 size : {8u, 4u, 2u, 1u}) {
                    a.testi(false, RDX, size);
                    const u32 skip = a.jcc8(CC_E);
                    if (size < 4) a.vmovd_from(RAX, 0);
                    note_site(index);
                    if (size == 8) a.vstore64(at(RCX), 0);
                    else if (size == 4) a.vstore32(at(RCX), 0);
                    else if (size == 2) a.store16(at(RCX), RAX);
                    else a.store8(at(RCX), RAX);
                    if (size > 1) a.vshift_imm(0x73, 3, 0, 0, size), a.alui(ADD, true, RCX, static_cast<i32>(size));
                    a.bind8(skip);
                }
                if (left) a.bind8(done);
                return result::done;
            }

            // ---- Bits ----
            case op_id::vand: return two(1, 0xdb, va, vb);
            case op_id::vandc: return two(1, 0xdf, vb, va);
            case op_id::mfvscr: {
                if (!L.vscr) break;
                uses_vec = true;
                const u8 d = vdef(vd);
                a.vload32(d, at(CPU, L.vscr));
                a.vshift_imm(0x73, 7, d, d, 12); // its last word
                return result::done;
            }
            // Another NJ is another mode (ci::vec_off): out through mode_stub, which chooses the run state again.
            case op_id::mtvscr: {
                if (!L.vscr || !native_modes()) break;
                uses_vec = true;
                a.vex(1, 3, 0x16, false, false, vuse(vb), 0, RCX, 1), a.put8(3); // vpextrd
                a.alui(AND, false, RCX, 1 << 16 | 1);
                a.mov(false, RAX, at(CPU, L.vscr));
                a.store(false, at(CPU, L.vscr), RCX);
                a.alu(XOR, false, RAX, RCX);
                a.testi(false, RAX, 1u << 16);
                a.jcc(CC_NE, later([this, index] {
                                 refund(index + 1), write_back();
                                 full_pc(RDX, next_address());
                                 a.mov(true, RCX, at(CPU, L.msr));
                                 enter_mode();
                             }).from);
                return result::done;
            }
            case op_id::vor:
                if (va == vb) {
                    uses_vec = true;
                    const u8 x = vuse(va);
                    a.vcopy(vdef(vd), x);
                    return result::done;
                }
                return two(1, 0xeb, va, vb);
            case op_id::vxor:
                if (va == vb) return uses_vec = true, vconstant(vd, 0, 0), result::done;
                return two(1, 0xef, va, vb);
            case op_id::vnor: {
                uses_vec = true;
                const u8 x = vuse(va);
                const opnd y = vrm(vb);
                a.v3(1, 0xeb, 0, x, y);
                a.v3(1, 0xef, vdef(vd), 0, a.k64(ONES));
                return result::done;
            }
            // vA's bits where the mask's are clear, vB's where set; vsel128's mask is vD's old value.
            case op_id::vsel: {
                uses_vec = true;
                const u8 m = vuse(v128 ? vd : (op >> 6) & 31), x = vuse(va), y = vuse(vb);
                a.v3(1, 0xdb, 0, m, y);
                a.v3(1, 0xdf, 1, m, x);
                a.v3(1, 0xeb, vdef(vd), 0, u8{1});
                return result::done;
            }

            // ---- Elements ----
            case op_id::vaddubm: if (v128) break; return two(1, 0xfc, va, vb);
            case op_id::vadduhm: if (v128) break; return two(1, 0xfd, va, vb);
            case op_id::vadduwm: return two(1, 0xfe, va, vb);
            case op_id::vsububm: if (v128) break; return two(1, 0xf8, va, vb);
            case op_id::vsubuhm: if (v128) break; return two(1, 0xf9, va, vb);
            case op_id::vsubuwm: if (v128) break; return two(1, 0xfa, va, vb);
            case op_id::vmaxub: if (v128) break; return two(1, 0xde, va, vb);
            case op_id::vmaxsh: if (v128) break; return two(1, 0xee, va, vb);
            case op_id::vmaxsb: if (v128) break; return two(2, 0x3c, va, vb);
            case op_id::vmaxuh: if (v128) break; return two(2, 0x3e, va, vb);
            case op_id::vmaxsw: return two(2, 0x3d, va, vb);
            case op_id::vmaxuw: return two(2, 0x3f, va, vb);
            case op_id::vminub: if (v128) break; return two(1, 0xda, va, vb);
            case op_id::vminsh: if (v128) break; return two(1, 0xea, va, vb);
            case op_id::vminsb: if (v128) break; return two(2, 0x38, va, vb);
            case op_id::vminuh: if (v128) break; return two(2, 0x3a, va, vb);
            case op_id::vminsw: return two(2, 0x39, va, vb);
            case op_id::vminuw: return two(2, 0x3b, va, vb);
            case op_id::vavgub: if (v128) break; return two(1, 0xe0, va, vb);
            case op_id::vavguh: if (v128) break; return two(1, 0xe3, va, vb);
            case op_id::vavgsb: case op_id::vavgsh: {
                if (v128) break;
                uses_vec = true;
                const mem sign = bid == op_id::vavgsb ? a.k8(0x80) : a.k32(0x80008000u);
                const u8 x = vuse(va), y = vuse(vb);
                a.v3(1, 0xef, 0, x, sign), a.v3(1, 0xef, 1, y, sign);
                a.v3(1, bid == op_id::vavgsb ? 0xe0 : 0xe3, 0, 0, u8{1});
                a.v3(1, 0xef, vdef(vd), 0, sign);
                return result::done;
            }
            case op_id::vavguw: case op_id::vavgsw: { // (a | b) - ((a ^ b) >> 1)
                if (v128) break;
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb);
                a.v3(1, 0xeb, 0, x, y), a.v3(1, 0xef, 1, x, y);
                a.vshift_imm(0x72, bid == op_id::vavguw ? 2 : 4, 1, 1, 1);
                a.v3(1, 0xfa, vdef(vd), 0, u8{1});
                return result::done;
            }
            // The saturating sums and differences, VSCR[SAT] where the wrapping one differs.
            case op_id::vaddubs: case op_id::vadduhs: case op_id::vaddsbs: case op_id::vaddshs: case op_id::vsububs: case op_id::vsubuhs:
            case op_id::vsubsbs: case op_id::vsubshs: case op_id::vadduws: case op_id::vsubuws: case op_id::vaddsws: case op_id::vsubsws: {
                if (v128 || !L.vscr) break;
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb);
                struct row { op_id id; u8 saturating, wrapping; };
                static constexpr row rows[] = {
                    {op_id::vaddubs, 0xdc, 0xfc}, {op_id::vadduhs, 0xdd, 0xfd}, {op_id::vaddsbs, 0xec, 0xfc}, {op_id::vaddshs, 0xed, 0xfd},
                    {op_id::vsububs, 0xd8, 0xf8}, {op_id::vsubuhs, 0xd9, 0xf9}, {op_id::vsubsbs, 0xe8, 0xf8}, {op_id::vsubshs, 0xe9, 0xf9},
                    {op_id::vadduws, 0, 0xfe},    {op_id::vsubuws, 0, 0xfa},    {op_id::vaddsws, 0, 0xfe},    {op_id::vsubsws, 0, 0xfa},
                };
                const row *r = rows;
                while (r->id != bid) ++r;
                a.v3(1, r->wrapping, 1, x, y);
                if (r->saturating) a.v3(1, r->saturating, 0, x, y);
                else if (bid == op_id::vadduws) {
                    a.v3(1, 0xef, 0, y, a.k64(ONES));
                    a.v38(0x3b, 0, 0, x); // min(a, ~b) + b
                    a.v3(1, 0xfe, 0, 0, y);
                } else if (bid == op_id::vsubuws) {
                    a.v38(0x3f, 0, x, y); // max(a, b) - b
                    a.v3(1, 0xfa, 0, 0, y);
                } else {
                    // Overflowed (the sign's bit of a word): the largest value of a's sign.
                    a.v3(1, 0xef, 2, x, u8{1});
                    a.v3(1, 0xef, 3, bid == op_id::vaddsws ? y : x, bid == op_id::vaddsws ? u8{1} : y);
                    a.v3(1, 0xdb, 2, 2, u8{3});
                    a.vshift_imm(0x72, 4, 3, x, 31);
                    a.v3(1, 0xef, 3, 3, a.k32(0x7fffffffu));
                    a.v3a(0x4a, 0, 1, u8{3}, 2 << 4);
                }
                const u8 d = vdef(vd);
                a.vcopy(d, 0);
                saturated(1, d);
                return result::done;
            }
            case op_id::vcmpequb: case op_id::vcmpequh: case op_id::vcmpequw: case op_id::vcmpgtsb: case op_id::vcmpgtsh: case op_id::vcmpgtsw:
            case op_id::vcmpgtub: case op_id::vcmpgtuh: case op_id::vcmpgtuw: {
                if (v128 && id != op_id::vcmpequw128) break;
                const bool equal = bid == op_id::vcmpequb || bid == op_id::vcmpequh || bid == op_id::vcmpequw;
                const bool sign = bid == op_id::vcmpgtsb || bid == op_id::vcmpgtsh || bid == op_id::vcmpgtsw;
                const u32 size = bid == op_id::vcmpequb || bid == op_id::vcmpgtsb || bid == op_id::vcmpgtub   ? 0
                                 : bid == op_id::vcmpequh || bid == op_id::vcmpgtsh || bid == op_id::vcmpgtuh ? 1
                                                                                                              : 2;
                if (equal || sign) two(1, (equal ? 0x74 : 0x64) + size, va, vb);
                else {
                    uses_vec = true;
                    const mem top = size == 0 ? a.k8(0x80) : size == 1 ? a.k32(0x80008000u) : a.k32(0x80000000u);
                    const u8 x = vuse(va), y = vuse(vb);
                    a.v3(1, 0xef, 0, x, top), a.v3(1, 0xef, 1, y, top);
                    a.v3(1, 0x64 + size, vdef(vd), 0, u8{1});
                }
                if (records) record_cr6(s.vhost[vd]);
                return result::done;
            }

            // ---- Shifts ----
            case op_id::vslw: case op_id::vsrw: case op_id::vsraw: {
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb);
                a.v3(1, 0xdb, 0, y, a.k32(31));
                a.v38(bid == op_id::vslw ? 0x47 : bid == op_id::vsrw ? 0x45 : 0x46, vdef(vd), x, u8{0});
                return result::done;
            }
            case op_id::vrlw: {
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb);
                a.v3(1, 0xdb, 0, y, a.k32(31));
                a.vload(1, a.k32(32)), a.v3(1, 0xfa, 1, 1, u8{0});
                a.v38(0x47, 0, x, u8{0}), a.v38(0x45, 1, x, u8{1});
                a.v3(1, 0xeb, vdef(vd), 0, u8{1});
                return result::done;
            }
            // Each word's two halfwords apart, each shifted as a word by its own count.
            case op_id::vslh: case op_id::vsrh: case op_id::vsrah: {
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb);
                a.v3(1, 0xdb, 0, y, a.k32(15));
                a.vshift_imm(0x72, 2, 1, y, 16), a.v3(1, 0xdb, 1, 1, a.k32(15));
                if (bid == op_id::vslh) {
                    a.v38(0x47, 2, x, u8{0});
                    a.v3(1, 0xdb, 3, x, a.k32(0xffff0000u)), a.v38(0x47, 3, 3, u8{1});
                } else if (bid == op_id::vsrh) {
                    a.v3(1, 0xdb, 2, x, a.k32(0x0000ffffu)), a.v38(0x45, 2, 2, u8{0});
                    a.v38(0x45, 3, x, u8{1});
                } else {
                    a.vshift_imm(0x72, 6, 2, x, 16), a.v38(0x46, 2, 2, u8{0}), a.vshift_imm(0x72, 2, 2, 2, 16);
                    a.v38(0x46, 3, x, u8{1});
                }
                a.v3a(0x0e, vdef(vd), 2, u8{3}, 0xaa);
                return result::done;
            }

            // ---- Halfword products ----
            // The even elements are the words' upper halves, the odd ones their lower.
            case op_id::vmulesh: case op_id::vmulosh: {
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb);
                a.v3(1, 0xdb, 0, x, a.k32(bid == op_id::vmulesh ? 0xffff0000u : 0x0000ffffu));
                a.v3(1, 0xf5, vdef(vd), 0, y);
                return result::done;
            }
            case op_id::vmuleuh: case op_id::vmulouh: {
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb);
                if (bid == op_id::vmuleuh) a.vshift_imm(0x72, 2, 0, x, 16), a.vshift_imm(0x72, 2, 1, y, 16);
                else a.v3(1, 0xdb, 0, x, a.k32(0x0000ffffu)), a.v3(1, 0xdb, 1, y, a.k32(0x0000ffffu));
                a.v38(0x40, vdef(vd), 0, u8{1});
                return result::done;
            }
            case op_id::vmladduhm: case op_id::vmsumshm: {
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb), z = vuse((op >> 6) & 31);
                a.v3(1, bid == op_id::vmladduhm ? 0xd5 : 0xf5, 0, x, y);
                a.v3(1, bid == op_id::vmladduhm ? 0xfd : 0xfe, vdef(vd), 0, z);
                return result::done;
            }
            // (vA * vB, with 0x4000 added for the rounding one) >> 15, and vC, saturating: each word's halves apart, as words.
            case op_id::vmhaddshs: case op_id::vmhraddshs: {
                if (!L.vscr) break;
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb), z = vuse((op >> 6) & 31);
                a.v3(1, 0xdb, 0, x, a.k32(0x0000ffffu)), a.v3(1, 0xf5, 0, 0, y);
                a.v3(1, 0xdb, 1, x, a.k32(0xffff0000u)), a.v3(1, 0xf5, 1, 1, y);
                if (bid == op_id::vmhraddshs) a.v3(1, 0xfe, 0, 0, a.k32(0x4000)), a.v3(1, 0xfe, 1, 1, a.k32(0x4000));
                a.vshift_imm(0x72, 4, 0, 0, 15), a.vshift_imm(0x72, 4, 1, 1, 15);
                a.vshift_imm(0x72, 6, 2, z, 16), a.vshift_imm(0x72, 4, 2, 2, 16), a.v3(1, 0xfe, 0, 0, u8{2});
                a.vshift_imm(0x72, 4, 2, z, 16), a.v3(1, 0xfe, 1, 1, u8{2});
                a.v3(1, 0xfe, 2, 0, a.k32(0x8000)), a.v3(1, 0xfe, 3, 1, a.k32(0x8000));
                a.v3(1, 0xeb, 2, 2, u8{3}), a.vshift_imm(0x72, 2, 2, 2, 16);
                a.v3(1, 0x6b, 0, 0, u8{1});
                a.vshift_imm(0x73, 3, 1, 0, 8);
                a.v3(1, 0x61, vdef(vd), 0, u8{1});
                saturated(2);
                return result::done;
            }
            // Each word's two halfwords apart, each in both halves of a word, shifted left by its own count: the rotated
            // halfword is the word's upper half.
            case op_id::vrlh: {
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb);
                a.v3(1, 0xdb, 0, y, a.k32(15));
                a.vshift_imm(0x72, 2, 1, y, 16), a.v3(1, 0xdb, 1, 1, a.k32(15));
                a.v38(0x00, 2, x, control([](u32 p) { return (p & ~3u) | (p & 1); }));
                a.v38(0x00, 3, x, control([](u32 p) { return (p & ~3u) | 2 | (p & 1); }));
                a.v38(0x47, 0, 2, u8{0}), a.v38(0x47, 1, 3, u8{1});
                a.vshift_imm(0x72, 2, 0, 0, 16);
                a.v3a(0x0e, vdef(vd), 0, u8{1}, 0xaa);
                return result::done;
            }
            // Whole octets, (vB's byte 15 >> 3) & 15 of them.
            case op_id::vslo: case op_id::vsro: {
                uses_vec = true;
                const bool left = bid == op_id::vslo;
                const u8 x = vuse(va), y = vuse(vb);
                a.v38(0x00, 0, y, a.k8(12));
                a.vshift_imm(0x71, 2, 0, 0, 3), a.v3(1, 0xdb, 0, 0, a.k8(15));
                if (left) a.v3(1, 0xfc, 0, 0, control([](u32 p) { return (p ^ 3) + 0x70; }));
                else a.vload(1, rev32()), a.v3(1, 0xf8, 0, 1, u8{0});
                a.v3(1, 0xef, 0, 0, a.k8(3));
                a.v38(0x00, vdef(vd), x, u8{0});
                return result::done;
            }
            // The register as one number, by vB's low three bits.
            case op_id::vsl: case op_id::vsr: {
                if (v128) break;
                uses_vec = true;
                const bool left = bid == op_id::vsl;
                const u8 x = vuse(va), y = vuse(vb);
                const u32 along = left ? 0x47 : 0x45, across = left ? 0x45 : 0x47;
                a.v3i(1, 0x70, 0, 0, x, 0xb1);
                a.v3i(1, 0x70, 1, 0, y, 0xff), a.v3(1, 0xdb, 1, 1, a.k64(7));
                a.vload(2, a.k64(64)), a.v3(1, 0xfb, 2, 2, u8{1});
                a.vshift_imm(0x73, left ? 3 : 7, 3, 0, 8);
                a.vex(1, 2, along, true, false, 0, 0, u8{1});
                a.vex(1, 2, across, true, false, 3, 3, u8{2});
                a.v3(1, 0xeb, 0, 0, u8{3});
                a.v3i(1, 0x70, vdef(vd), 0, u8{0}, 0xb1);
                return result::done;
            }

            // ---- Permutes ----
            case op_id::vspltw: return shuffle_words(vb, (imm5 % 4) * 0x55);
            case op_id::vsplth: if (v128) break; return shuffle_bytes(vb, control([&](u32 p) { return 2 * ((imm5 & 7) ^ 1) + (p & 1); }));
            case op_id::vspltb: if (v128) break; return shuffle_bytes(vb, a.k8(static_cast<u8>((imm5 & 15) ^ 3)));
            case op_id::vspltisw: case op_id::vspltish: case op_id::vspltisb: {
                if (v128 && bid != op_id::vspltisw) break;
                uses_vec = true;
                const u32 v = static_cast<u32>(static_cast<i32>(imm5 << 27) >> 27);
                const u32 w = bid == op_id::vspltisw ? v : bid == op_id::vspltish ? (v & 0xffff) * 0x10001u : (v & 0xff) * 0x01010101u;
                const u64 q = static_cast<u64>(w) << 32 | w;
                vconstant(vd, q, q);
                return result::done;
            }
            case op_id::vmrghw: return two(1, 0x62, va, vb);
            case op_id::vmrglw: return two(1, 0x6a, va, vb);
            case op_id::vmrghh: case op_id::vmrglh: case op_id::vmrghb: case op_id::vmrglb: {
                uses_vec = true;
                const u32 code = bid == op_id::vmrghh ? 0x61 : bid == op_id::vmrglh ? 0x69 : bid == op_id::vmrghb ? 0x60 : 0x68;
                const u8 x = vuse(va), y = vuse(vb);
                a.v3(1, code, 0, y, x);
                a.v3i(1, 0x70, vdef(vd), 0, u8{0}, 0xb1);
                return result::done;
            }
            case op_id::vpermwi128: {
                const u32 perm = imm5 | (((op >> 6) & 7) << 5);
                return shuffle_words(vb, ((perm >> 6) & 3) | ((perm >> 4) & 3) << 2 | ((perm >> 2) & 3) << 4 | (perm & 3) << 6);
            }
            // Byte i of vD is byte (vC's byte i & 31) of vA then vB.
            case op_id::vperm: {
                uses_vec = true;
                const u8 c = vuse(v128 ? (op >> 6) & 7 : (op >> 6) & 31), x = vuse(va), y = vuse(vb);
                a.v3(1, 0xef, 0, c, a.k8(3)), a.v3(1, 0xdb, 0, 0, a.k8(31));
                if (va == vb) return a.v38(0x00, vdef(vd), x, u8{0}), result::done;
                a.v38(0x00, 1, x, u8{0}), a.v38(0x00, 2, y, u8{0});
                a.vshift_imm(0x71, 6, 0, 0, 3); // the index's bit 4 to its byte's top
                a.v3a(0x4c, vdef(vd), 1, u8{2}, 0 << 4);
                return result::done;
            }
            // Bytes sh to sh + 15 of vA then vB.
            case op_id::vsldoi: {
                uses_vec = true;
                const u32 sh = (op >> 6) & 15;
                if (va == vb && !(sh & 3)) return shuffle_words(va, (0xe4e4u >> (sh / 2)) & 0xff);
                const u8 x = vuse(va), y = vuse(vb);
                if (!(sh & 3)) return a.v3a(0x0f, vdef(vd), y, x, sh), result::done;
                if (va == vb) return shuffle_bytes(va, control([&](u32 p) { return (((p ^ 3) + sh) & 15) ^ 3; }));
                const auto part = [&](u32 from) {
                    return control([&](u32 p) {
                        const u32 from_a = (p ^ 3) + sh - from;
                        return from_a < 16 ? from_a ^ 3 : 0x80;
                    });
                };
                a.v38(0x00, 0, x, part(0)), a.v38(0x00, 1, y, part(16));
                a.v3(1, 0xeb, vdef(vd), 0, u8{1});
                return result::done;
            }
            // vB rotated left by z words, those of its words IMM selects put into vD.
            case op_id::vrlimi128: {
                uses_vec = true;
                const u32 mask = (op >> 16) & 15, z = (op >> 6) & 3;
                const u32 lanes = (mask >> 3 & 1) | (mask >> 1 & 2) | (mask << 1 & 4) | (mask << 3 & 8);
                const u8 y = vuse(vb);
                u8 v = y;
                if (z) a.v3i(1, 0x70, 0, 0, y, (0xe4e4u >> (2 * z)) & 0xff), v = 0;
                if (lanes == 15) return a.vcopy(vdef(vd), v), result::done;
                const u8 old = vuse(vd);
                a.v3a(0x02, vdef(vd), old, v, lanes);
                return result::done;
            }
            // Elements 0-3 (or the low half's), signed, to twice the width.
            // (VMX128's two: the bytes, or with vA 0x60 the halfwords.)
            case op_id::vupkhsh: case op_id::vupklsh: case op_id::vupkhsb: case op_id::vupklsb: {
                if (v128 && va != 0 && va != 0x60) break;
                uses_vec = true;
                const bool low = bid == op_id::vupklsh || bid == op_id::vupklsb;
                const bool bytes = (bid == op_id::vupkhsb || bid == op_id::vupklsb) && !(v128 && va);
                const u8 x = vuse(vb);
                const u8 d = vdef(vd);
                if (bytes) a.v38(0x00, 0, x, control([&](u32 p) { return p < 8 ? ((p ^ 1) + (low ? 8 : 0)) ^ 3 : 0x80; }));
                else a.v38(0x00, 0, x, control([&](u32 p) { return p < 8 ? 2 * ((p / 2 + (low ? 4 : 0)) ^ 1) + (p & 1) : 0x80; }));
                a.v38(bytes ? 0x20 : 0x23, d, 0, u8{0});
                return result::done;
            }
            // vA's then vB's elements, each its low half.
            case op_id::vpkuwum: case op_id::vpkuhum: {
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb);
                const mem c = bid == op_id::vpkuwum ? control([](u32 p) { return p < 8 ? 4 * ((p / 2) ^ 1) + (p & 1) : 0x80; })
                                                    : control([](u32 p) { return p < 8 ? 2 * ((p ^ 3) ^ 1) : 0x80; });
                a.v38(0x00, 0, x, c), a.v38(0x00, 1, y, c);
                a.v3(1, 0x6c, vdef(vd), 0, u8{1});
                return result::done;
            }
            // The others that saturate: out of range where the bits above the result's are not clear (a signed byte's once 0x80 is
            // added). The host packs signed elements, so unsigned ones are brought to the result's largest first.
            case op_id::vpkshss: case op_id::vpkshus: case op_id::vpkswus: case op_id::vpkuhus: case op_id::vpkuwus: {
                if (!L.vscr) break;
                uses_vec = true;
                const bool words = bid == op_id::vpkswus || bid == op_id::vpkuwus;
                u8 x = vuse(va), y = vuse(vb);
                if (bid == op_id::vpkshss) {
                    a.v3(1, 0xfd, 1, x, a.k32(0x00800080u)), a.v3(1, 0xfd, 2, y, a.k32(0x00800080u));
                    a.v3(1, 0xeb, 1, 1, u8{2});
                } else a.v3(1, 0xeb, 1, x, y);
                a.v3(1, 0xdb, 1, 1, a.k32(words ? 0xffff0000u : 0xff00ff00u));
                if (bid == op_id::vpkuhus || bid == op_id::vpkuwus) {
                    const mem most = a.k32(words ? 0x0000ffffu : 0x00ff00ffu);
                    a.v38(words ? 0x3b : 0x3a, 0, x, most), a.v38(words ? 0x3b : 0x3a, 2, y, most);
                    x = 0, y = 2;
                }
                if (words) a.v38(0x2b, 0, x, y);
                else a.v3(1, bid == op_id::vpkshss ? 0x63 : 0x67, 0, x, y);
                a.v38(0x00, vdef(vd), 0, control([](u32 p) { return p ^ 2; }));
                saturated(1);
                return result::done;
            }
            case op_id::vpkswss: {
                if (!L.vscr) break;
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb);
                // Outside a halfword's range: a bit left above it once 0x8000 is added.
                a.v3(1, 0xfe, 1, x, a.k32(0x8000)), a.v3(1, 0xfe, 2, y, a.k32(0x8000));
                a.v3(1, 0xeb, 1, 1, u8{2});
                a.vshift_imm(0x72, 2, 1, 1, 16);
                a.v3(1, 0x6b, 0, x, y);
                a.v38(0x00, vdef(vd), 0, control([](u32 p) { return p ^ 2; }));
                saturated(1);
                return result::done;
            }

            // ---- Floating point (non-Java mode: vector_mode()'s MXCSR) ----
            case op_id::vaddfp: return float_two(0x58, vd, va, vb);
            case op_id::vsubfp: return float_two(0x5c, vd, va, vb);
            case op_id::vmulfp128: return float_two(0x59, vd, va, vb);
            // The product rounded to single, then the sum.
            case op_id::vmaddfp: case op_id::vnmsubfp: case op_id::vmaddcfp128: {
                uses_vec = true;
                vector_mode();
                const u32 vc = (op >> 6) & 31;
                const u32 ky = id == op_id::vmaddcfp128 ? vd : v128 ? vb : vc, kz = id == op_id::vmaddcfp128 ? vb : v128 ? vd : vb;
                const u8 x = vuse(va), y = vuse(ky), z = vuse(kz);
                a.v3(0, 0x59, 0, x, y);
                if (bid != op_id::vnmsubfp) return a.v3(0, 0x58, vdef(vd), 0, z), result::done;
                a.v3(0, 0x57, 1, z, a.k32(0x80000000u));
                a.v3(0, 0x58, 0, 0, u8{1});
                a.v3(0, 0x57, vdef(vd), 0, a.k32(0x80000000u));
                return result::done;
            }
            case op_id::vmsum3fp128: case op_id::vmsum4fp128: {
                uses_vec = true;
                vector_mode();
                const u8 x = vuse(va);
                const opnd y = vrm(vb);
                a.v3(0, 0x59, 0, x, y);
                if (id == op_id::vmsum3fp128) a.v3(0, 0x57, 1, 1, u8{1}), a.v3a(0x02, 0, 0, u8{1}, 8); // a fourth +0
                a.v3i(1, 0x70, 1, 0, u8{0}, 0xf5);
                a.v3(0, 0x58, 0, 0, u8{1}); // p0 + p1, p2 + p3 in lanes 0 and 2
                a.v3i(1, 0x70, 1, 0, u8{0}, 0xaa);
                a.v3(2, 0x58, 0, 0, u8{1});
                a.v3i(1, 0x70, vdef(vd), 0, u8{0}, 0);
                return result::done;
            }
            case op_id::vrefp: case op_id::vrsqrtefp: {
                uses_vec = true;
                vector_mode();
                u8 x = vuse(vb);
                if (bid == op_id::vrsqrtefp) a.v3(0, 0x51, 0, 0, x), x = 0;
                a.vload(1, a.k32(fbits(1.0f)));
                a.v3(0, 0x5e, vdef(vd), 1, x);
                return result::done;
            }
            case op_id::vcmpeqfp: case op_id::vcmpgefp: case op_id::vcmpgtfp: {
                uses_vec = true;
                vector_mode();
                const u8 x = vuse(va), y = vuse(vb);
                if (bid == op_id::vcmpeqfp) a.v3i(0, 0xc2, vdef(vd), x, y, 0);
                else a.v3i(0, 0xc2, vdef(vd), y, x, bid == op_id::vcmpgefp ? 0x12 : 0x11);
                if (records) record_cr6(s.vhost[vd]);
                return result::done;
            }
            // Bit 0 where a > b, bit 1 where a < -b, both for a NaN; recorded, EQ's place where all are within.
            case op_id::vcmpbfp: {
                uses_vec = true;
                vector_mode();
                const u8 x = vuse(va), y = vuse(vb);
                a.v3(0, 0x57, 1, y, a.k32(0x80000000u));
                a.v3i(0, 0xc2, 0, x, y, 6), a.v3i(0, 0xc2, 1, x, u8{1}, 9); // not <=, not >=
                a.vshift_imm(0x72, 6, 0, 0, 31), a.vshift_imm(0x72, 6, 1, 1, 31), a.vshift_imm(0x72, 2, 1, 1, 1);
                const u8 d = vdef(vd);
                a.v3(1, 0xeb, d, 0, u8{1});
                if (records) {
                    a.vex(1, 2, 0x17, false, false, d, 0, d);
                    a.setcc(CC_E, RAX), a.movzx8(RAX, RAX), a.alu(ADD, false, RAX, RAX);
                    a.store8(crf_at(6), RAX);
                    s.cr[6] = {};
                }
                return result::done;
            }
            case op_id::vrfin: case op_id::vrfiz: case op_id::vrfip: case op_id::vrfim: {
                uses_vec = true;
                vector_mode();
                const opnd x = vrm(vb);
                a.v3a(0x08, vdef(vd), 0, x, bid == op_id::vrfin ? 8 : bid == op_id::vrfim ? 9 : bid == op_id::vrfip ? 10 : 11);
                return result::done;
            }
            // A NaN operand gives that NaN, vA's first; +0 above -0. (Times 1: denormals to zeros and NaNs quieted.)
            case op_id::vmaxfp: case op_id::vminfp: {
                uses_vec = true;
                vector_mode();
                const bool most = bid == op_id::vmaxfp;
                const u8 x = vuse(va), y = vuse(vb);
                const mem one = a.k32(fbits(1.0f));
                a.v3(0, 0x59, 0, x, one), a.v3(0, 0x59, 1, y, one);
                a.v3(0, most ? 0x5f : 0x5d, 2, 0, u8{1}), a.v3(0, most ? 0x5f : 0x5d, 3, 1, u8{0});
                a.v3(0, most ? 0x54 : 0x56, 2, 2, u8{3});
                a.v3i(0, 0xc2, 3, 1, u8{1}, 3), a.v3a(0x4a, 2, 2, u8{1}, 3 << 4);
                a.v3i(0, 0xc2, 3, 0, u8{0}, 3), a.v3a(0x4a, vdef(vd), 2, u8{0}, 3 << 4);
                return result::done;
            }
            // Floats times 2^UIMM to words, toward zero, saturating (VSCR[SAT]), a NaN 0.
            case op_id::vctsxs: case op_id::vctuxs: case op_id::vcfpsxws128: case op_id::vcfpuxws128: {
                if (!L.vscr) break;
                uses_vec = true;
                vector_mode();
                const bool sign = id == op_id::vctsxs || id == op_id::vcfpsxws128;
                const u8 x = vuse(vb);
                a.v3(0, 0x59, 0, x, a.k32((127 + imm5) << 23));
                if (sign) {
                    a.vload(1, a.k32(fbits(2147483648.0f)));
                    a.v3i(0, 0xc2, 1, 1, u8{0}, 0x12);                        // from 2^31 up
                    a.v3i(0, 0xc2, 2, 0, a.k32(fbits(-2147483648.0f)), 0x11); // below -2^31
                    a.v3(1, 0xeb, 2, 2, u8{1});
                    a.v3(2, 0x5b, 3, 0, u8{0});
                    a.v3(1, 0xef, 1, 1, u8{3});
                    a.v3i(0, 0xc2, 3, 0, u8{0}, 7);
                    a.v3(1, 0xdb, vdef(vd), 1, u8{3});
                } else {
                    a.vload(1, a.k32(fbits(4294967296.0f)));
                    a.v3i(0, 0xc2, 1, 1, u8{0}, 0x12);                // from 2^32 up
                    a.v3i(0, 0xc2, 2, 0, a.k32(fbits(-1.0f)), 0x12);  // to -1
                    a.v3(1, 0xeb, 2, 2, u8{1});
                    a.v3(0, 0x57, 3, 3, u8{3}), a.v3(0, 0x5f, 0, 0, u8{3}); // not below 0; a NaN 0
                    a.vload(3, a.k32(fbits(2147483648.0f)));
                    a.v3i(0, 0xc2, 3, 3, u8{0}, 0x12); // from 2^31 up: 2^31 less, then its bit
                    const u8 d = vdef(vd);
                    a.v3(1, 0xdb, d, 3, a.k32(fbits(2147483648.0f)));
                    a.v3(0, 0x5c, 0, 0, d);
                    a.v3(2, 0x5b, 0, 0, u8{0});
                    a.vshift_imm(0x72, 6, 3, 3, 31);
                    a.v3(1, 0xef, 0, 0, u8{3});
                    a.v3(1, 0xeb, d, 0, u8{1});
                }
                saturated(2);
                return result::done;
            }
            // Words to floats, times 2^-UIMM.
            case op_id::vcfsx: case op_id::vcfux: case op_id::vcsxwfp128: case op_id::vcuxwfp128: {
                uses_vec = true;
                vector_mode();
                const u8 x = vuse(vb);
                const u8 d = vdef(vd);
                if (id == op_id::vcfsx || id == op_id::vcsxwfp128) a.v3(0, 0x5b, 0, 0, x);
                else {
                    // Its halves, each exact: the sum rounds once.
                    a.vshift_imm(0x72, 2, 1, x, 16);
                    a.v3(1, 0xdb, 0, x, a.k32(0xffff));
                    a.v3(0, 0x5b, 0, 0, u8{0}), a.v3(0, 0x5b, 1, 0, u8{1});
                    a.v3(0, 0x59, 1, 1, a.k32(fbits(65536.0f)));
                    a.v3(0, 0x58, 0, 0, u8{1});
                }
                if (imm5) a.v3(0, 0x59, d, 0, a.k32((127 - imm5) << 23));
                else a.vcopy(d, 0);
                return result::done;
            }

            // ---- Direct3D's vertex formats (ppc_vmx.cpp's unpack_d3d and pack_d3d) ----
            // D3DCOLOR, NORMSHORT2/4 and FLOAT16_2/4; the packed 10- and 20-bit formats are the interpreter's.
            case op_id::vupkd3d128: {
                const u32 type = imm5 >> 2;
                if (type != 0 && type != 1 && type != 3 && type != 4 && type != 5) return result::end_before;
                uses_vec = true;
                const u8 x = vuse(vb), d = vdef(vd);
                if (type == 0) {
                    a.v38(0x00, 0, x, a.k128(0xFFFFFF0DFFFFFF0Eull, 0xFFFFFF0FFFFFFF0Cull));
                    a.v3(1, 0xeb, d, 0, a.k32(fbits(1.0f)));
                    return result::done;
                }
                const mem halves = control([](u32 p) { return p < 8 ? 2 * ((p / 2 + 4) ^ 1) + (p & 1) : 0x80; });
                a.v38(0x00, 0, x, halves);
                if (type == 1 || type == 4) {
                    // 3.0's bits plus the halfword; -32768 a quiet NaN.
                    a.v38(0x23, 0, 0, u8{0});
                    a.v3(1, 0x76, 1, 0, a.k32(0xffff8000u));
                    a.v3(1, 0xfe, 0, 0, a.k32(fbits(3.0f)));
                    a.v3a(0x4a, 0, 0, a.k32(0x7fc00000u), 1 << 4);
                } else a.v38(0x13, 0, 0, u8{0});
                if (type == 1 || type == 3) a.v3(1, 0x6d, d, 0, a.k64(0x3f80000000000000ull)); // words 2 and 3: 0 and 1
                else a.vcopy(d, 0);
                return result::done;
            }
            case op_id::vpkd3d128: {
                const u32 type = imm5 >> 2, pack = imm5 & 3, shift = (op >> 6) & 3;
                if ((type != 0 && type != 1 && type != 3 && type != 4 && type != 5) || pack == 0) return result::end_before;
                uses_vec = true;
                const u8 x = vuse(vb), old = vuse(vd);
                if (type == 3 || type == 5) {
                    a.vex(1, 3, 0x1d, false, false, x, 0, u8{0}, 1), a.put8(3); // vcvtps2ph, toward zero
                    a.v3i(3, 0x70, 0, 0, u8{0}, 0xb1);
                    a.vshift_imm(0x73, 7, 0, 0, type == 5 ? 8 : 12);
                } else {
                    const bool color = type == 0;
                    a.v3(0, 0x5f, 0, x, a.k32(color ? 0x40400000u : 0x403f8001u));
                    a.v3(0, 0x5d, 0, 0, a.k32(color ? 0x404000ffu : 0x40407fffu));
                    a.v38(0x00, 0, 0, a.k128(ONES, color ? 0x0C000408FFFFFFFFull : type == 4 ? 0x09080D0C01000504ull : 0x01000504FFFFFFFFull));
                }
                // Its words 2 and 3 into vD's.
                u32 lanes = 0, from = 0xe4;
                const auto place = [&](u32 to, u32 source) { lanes |= 1u << to, from = (from & ~(3u << (2 * to))) | source << (2 * to); };
                if (pack == 1) place(3 - shift, 3);
                else if (shift < 3) place(2 - shift, 2), place(3 - shift, 3);
                else if (pack == 2) place(0, 3);
                else place(3, 2);
                if (from != 0xe4) a.v3i(1, 0x70, 0, 0, u8{0}, from);
                a.v3a(0x02, vdef(vd), old, u8{0}, lanes);
                return result::done;
            }
            default: break;
        }
        // Any other that only computes: the interpreter's own handler, the registers in memory.
        if (name[0] != 'v' || name.starts_with("vpkd") || name.starts_with("vupkd") || !e->exec) return result::end_before;
        uses_vec = true;
        write_back();
        a.lea(true, RCX, at(CPU)), a.mov_imm(RDX, op), a.mov_imm(R8, reinterpret_cast<u64>(e->exec));
        if (final) handled.push_back(op);
        call(c_entry<HANDLER>(&native_run_handler));
        forget(true);
        return result::done;
    }
