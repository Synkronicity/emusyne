// The cell for op at cia, or false where this CI has none (the interpreter runs it).
bool specialise(u32 op, u64 cia, bool sf, built &out, bool io = false, bool keyed = false) {
    const op_entry *e = decode(op);
    if (!e) return false;
    const std::string_view name = e->name;
    const op_id id = e->id;
    cell &c = out.first;
    const bool rc = f_rc(op);
    const auto r3 = [&](u32 rd, u32 ra, u32 rb) {
        c.p.r.rd = static_cast<u8>(rd);
        c.p.r.ra = static_cast<u8>(ra);
        c.p.r.rb = static_cast<u8>(rb);
    };
    const auto next_address = [&](u64 ea) { return sf ? ea : (ea & 0xffffffffull); };

    if (id == op_id::hostcall) {
        c.fn = sf ? &h_hostcall<true> : &h_hostcall<false>;
        out.extension.p.jump.target = op;
        out.extension.p.jump.next = static_cast<u32>(cia);
        out.uses_extension = true;
        out.terminator = true;
        return true;
    }
    if (id == op_id::addi || id == op_id::addis) {
        r3(f_rd(op), f_ra(op), 0);
        c.p.r.imm = id == op_id::addi ? f_simm(op) : static_cast<i32>(static_cast<u32>(f_simm(op)) << 16);
        if (id == op_id::addis && static_cast<i64>(static_cast<i32>(c.p.r.imm)) != static_cast<i64>(f_simm(op)) * 65536)
            return false; // the shifted immediate does not fit 32 bits signed (it always does: -2^31..2^31-2^16)
        c.fn = f_ra(op) ? &h_addi<false> : &h_addi<true>;
        return true;
    }
    if (id == op_id::mulli) {
        r3(f_rd(op), f_ra(op), 0);
        c.p.r.imm = f_simm(op);
        c.fn = &h_mulli;
        return true;
    }
    if (id == op_id::subfic) {
        r3(f_rd(op), f_ra(op), 0);
        c.p.r.imm = f_simm(op);
        c.fn = sf ? &h_subfic<true> : &h_subfic<false>;
        return true;
    }
    if (id == op_id::ori || id == op_id::oris || id == op_id::xori || id == op_id::xoris || id == op_id::andi_rc || id == op_id::andis_rc) {
        r3(f_rd(op), f_ra(op), 0);
        const bool shifted = name.back() == 's' || id == op_id::andis_rc;
        c.p.r.imm = static_cast<i32>(shifted ? f_uimm(op) << 16 : f_uimm(op));
        if (name[0] == 'o') c.fn = &h_logic_imm<op_or, false, false>;
        else if (name[0] == 'x') c.fn = &h_logic_imm<op_xor, false, false>;
        else c.fn = sf ? &h_logic_imm<op_and, true, true> : &h_logic_imm<op_and, true, false>;
        return true;
    }
    {
        handler h = nullptr;
        if (id == op_id::and_) h = PICK_RC_SF(h_logic, op_and);
        else if (id == op_id::andc) h = PICK_RC_SF(h_logic, op_andc);
        else if (id == op_id::or_) h = PICK_RC_SF(h_logic, op_or);
        else if (id == op_id::orc) h = PICK_RC_SF(h_logic, op_orc);
        else if (id == op_id::xor_) h = PICK_RC_SF(h_logic, op_xor);
        else if (id == op_id::nand) h = PICK_RC_SF(h_logic, op_nand);
        else if (id == op_id::nor) h = PICK_RC_SF(h_logic, op_nor);
        else if (id == op_id::eqv) h = PICK_RC_SF(h_logic, op_eqv);
        else if (id == op_id::slw) h = PICK_RC_SF(h_logic, op_slw);
        else if (id == op_id::srw) h = PICK_RC_SF(h_logic, op_srw);
        else if (id == op_id::sld) h = PICK_RC_SF(h_logic, op_sld);
        else if (id == op_id::srd) h = PICK_RC_SF(h_logic, op_srd);
        if (h) {
            r3(f_rd(op), f_ra(op), f_rb(op));
            c.fn = h;
            return true;
        }
        if (id == op_id::extsb) h = PICK_RC_SF(h_logic1, op_extsb);
        else if (id == op_id::extsh) h = PICK_RC_SF(h_logic1, op_extsh);
        else if (id == op_id::extsw) h = PICK_RC_SF(h_logic1, op_extsw);
        else if (id == op_id::cntlzw) h = PICK_RC_SF(h_logic1, op_cntlzw);
        else if (id == op_id::cntlzd) h = PICK_RC_SF(h_logic1, op_cntlzd);
        if (h) {
            r3(f_rd(op), f_ra(op), 0);
            c.fn = h;
            return true;
        }
        // XO forms, only without OE (OE sets OV and SO: the interpreter's).
        if (!f_oe(op)) {
            if (id == op_id::add) h = PICK_RC_SF(h_xo, op_add);
            else if (id == op_id::subf) h = PICK_RC_SF(h_xo, op_subf);
            else if (id == op_id::mullw) h = PICK_RC_SF(h_xo, op_mullw);
            else if (id == op_id::mulld) h = PICK_RC_SF(h_xo, op_mulld);
            else if (id == op_id::neg) h = PICK_RC_SF(h_neg);
        }
        if (id == op_id::mulhdu) h = PICK_RC_SF(h_xo, op_mulhdu);
        if (h) {
            r3(f_rd(op), f_ra(op), f_rb(op));
            c.fn = h;
            return true;
        }
    }
    if (id == op_id::srawi) {
        r3(f_rd(op), f_ra(op), (op >> 11) & 31);
        c.fn = PICK_RC_SF(h_srawi);
        return true;
    }
    if (id == op_id::rlwinm || id == op_id::rlwnm || id == op_id::rlwimi) {
        const u32 mb = (op >> 6) & 31, me = (op >> 1) & 31;
        const u64 mask = mask64(mb + 32, me + 32);
        const bool wrap = (mask >> 32) != 0;
        c.p.m.rs = static_cast<u8>(f_rd(op));
        c.p.m.ra = static_cast<u8>(f_ra(op));
        c.p.m.sh = static_cast<u8>((op >> 11) & 31);
        c.p.m.rb = static_cast<u8>(f_rb(op));
        c.p.m.mask = static_cast<u32>(mask);
#define PICK_ROT(T)                                                                                         \
    (wrap ? (rc ? (sf ? &T<true, true, true> : &T<true, false, true>) : (sf ? &T<false, true, true> : &T<false, false, true>)) \
          : (rc ? (sf ? &T<true, true, false> : &T<true, false, false>) : (sf ? &T<false, true, false> : &T<false, false, false>)))
        c.fn = id == op_id::rlwinm ? PICK_ROT(h_rlwinm) : id == op_id::rlwnm ? PICK_ROT(h_rlwnm) : PICK_ROT(h_rlwimi);
#undef PICK_ROT
        return true;
    }
    if (id == op_id::rldicl || id == op_id::rldicr || id == op_id::rldic || id == op_id::rldimi || id == op_id::rldcl || id == op_id::rldcr) {
        const u32 sh = ((op >> 11) & 31) | ((op & 2) << 4);
        const u32 mb = ((op >> 6) & 31) | (op & 0x20);
        u64 mask;
        bool insert = false, by_rb = false;
        if (id == op_id::rldicl) mask = mask64(mb, 63);
        else if (id == op_id::rldicr) mask = mask64(0, mb);
        else if (id == op_id::rldic) mask = mask64(mb, 63 - sh);
        else if (id == op_id::rldimi) mask = mask64(mb, 63 - sh), insert = true;
        else if (id == op_id::rldcl) mask = mask64(mb, 63), by_rb = true;
        else mask = mask64(0, mb), by_rb = true;
        c.p.m.rs = static_cast<u8>(f_rd(op));
        c.p.m.ra = static_cast<u8>(f_ra(op));
        c.p.m.sh = static_cast<u8>(sh);
        c.p.m.rb = static_cast<u8>(f_rb(op));
        out.extension.p.raw = mask;
        out.uses_extension = true;
#define PICK_RLD(I, B) (rc ? (sf ? &h_rld<true, true, I, B> : &h_rld<true, false, I, B>) : (sf ? &h_rld<false, true, I, B> : &h_rld<false, false, I, B>))
        c.fn = insert ? PICK_RLD(true, false) : by_rb ? PICK_RLD(false, true) : PICK_RLD(false, false);
#undef PICK_RLD
        return true;
    }
    if (id == op_id::cmpi || id == op_id::cmpli || id == op_id::cmp || id == op_id::cmpl) {
        const bool l = (op >> 21) & 1;
        r3(0, f_ra(op), f_rb(op));
        c.p.r.crf = static_cast<u8>(f_crf(op));
        if (id == op_id::cmpi) c.p.r.imm = f_simm(op), c.fn = l ? &h_cmp<true, true> : &h_cmp<false, true>;
        else if (id == op_id::cmp) c.fn = l ? &h_cmp<true, false> : &h_cmp<false, false>;
        else if (id == op_id::cmpli) c.p.r.imm = static_cast<i32>(f_uimm(op)), c.fn = l ? &h_cmpl<true, true> : &h_cmpl<false, true>;
        else c.fn = l ? &h_cmpl<true, false> : &h_cmpl<false, false>;
        return true;
    }
    const u32 spr = ((op >> 16) & 31) | (((op >> 11) & 31) << 5);
    if (id == op_id::mftb && (spr == 268 || spr == 269)) {
        r3(f_rd(op), 0, 0);
        c.fn = spr == 269 ? &h_mftb<true> : &h_mftb<false>;
        return true;
    }
    if ((id == op_id::mfspr || id == op_id::mtspr) && (spr == 8 || spr == 9)) {
        r3(f_rd(op), 0, 0);
        c.fn = id == op_id::mfspr ? (spr == 8 ? &h_mflr : &h_mfctr) : (spr == 8 ? &h_mtlr : &h_mtctr);
        return true;
    }
    if (id == op_id::mfcr) {
        r3(f_rd(op), 0, 0);
        c.fn = &h_mfcr;
        return true;
    }
    if (id == op_id::mtcrf) {
        r3(f_rd(op), 0, 0);
        const u32 fxm = (op >> 12) & 0xff;
        u32 mask = 0;
        for (u32 f = 0; f < 8; ++f)
            if (fxm & (0x80u >> f)) mask |= 0xf0000000u >> (f * 4);
        c.p.r.imm = static_cast<i32>(mask);
        c.fn = &h_mtcrf;
        return true;
    }
    if (id == op_id::sync || id == op_id::eieio) {
        c.fn = &h_sync;
        return true;
    }
    {
        handler h = nullptr;
        switch (id) {
            case op_id::crand: h = &h_cr_logical<cr_op::and_>; break;
            case op_id::crandc: h = &h_cr_logical<cr_op::andc>; break;
            case op_id::cror: h = &h_cr_logical<cr_op::or_>; break;
            case op_id::crorc: h = &h_cr_logical<cr_op::orc>; break;
            case op_id::crxor: h = &h_cr_logical<cr_op::xor_>; break;
            case op_id::crnand: h = &h_cr_logical<cr_op::nand>; break;
            case op_id::crnor: h = &h_cr_logical<cr_op::nor>; break;
            case op_id::creqv: h = &h_cr_logical<cr_op::eqv>; break;
            default: break;
        }
        if (h) {
            r3(f_rd(op), f_ra(op), f_rb(op));
            c.fn = h;
            return true;
        }
    }
    if (id == op_id::mcrf) {
        r3((op >> 23) & 7, (op >> 18) & 7, 0);
        c.fn = &h_mcrf;
        return true;
    }
    if (id == op_id::dcbt || id == op_id::dcbtst || id == op_id::dcbf || id == op_id::dcbst) {
        report_unmodelled("ppc instruction run as a no-op (no caches are modelled)", e->name);
        c.fn = &h_no_cache;
        return true;
    }
    if (id == op_id::rfid || id == op_id::hrfid || id == op_id::mtmsr || id == op_id::mtmsrd || (id == op_id::sc && ((op >> 5) & 0x7f) <= 1)) {
        c.fn = &h_msr_leave;
        c.p.raw = reinterpret_cast<u64>(e->exec);
        out.extension.p.jump.target = op;
        out.extension.p.jump.next = static_cast<u32>(cia);
        out.uses_extension = true;
        out.terminator = true;
        return true;
    }
    if (id == op_id::dcbz && fault_map::available) {
        const bool zero = f_ra(op) == 0, line = (op >> 21) & 1;
        r3(0, f_ra(op), f_rb(op));
        c.p.r.imm = 0;
        c.fn = line ? (zero ? (sf ? &h_dcbz<128, F_X0, true> : &h_dcbz<128, F_X0, false>) : (sf ? &h_dcbz<128, F_X, true> : &h_dcbz<128, F_X, false>))
                    : (zero ? (sf ? &h_dcbz<32, F_X0, true> : &h_dcbz<32, F_X0, false>) : (sf ? &h_dcbz<32, F_X, true> : &h_dcbz<32, F_X, false>));
        return true;
    }
    if (id == op_id::mfspr || id == op_id::mtspr) {
        // Storage SPRs (core::read_spr, write_spr), TLB_Index (947), whose write selects an entry to
        // read (h_mttlb_index), and TLB_VPN (948), whose write commits it (h_mttlb_vpn, the block's
        // end: mappings may change under it). Not: those reported (946, 950, 951, HIDs, LPCR...),
        // DEC, XER.
        const bool write = id == op_id::mtspr;
        handler h = nullptr;
        i32 index = 0;
        switch (spr) {
            case 18: h = write ? &h_mtspr_own<&regs_t::dsisr> : &h_mfspr_own<&regs_t::dsisr>; break;
            case 19: h = write ? &h_mtspr_own<&regs_t::dar> : &h_mfspr_own<&regs_t::dar>; break;
            case 26: h = write ? &h_mtspr_own<&regs_t::srr0> : &h_mfspr_own<&regs_t::srr0>; break;
            case 27: h = write ? &h_mtspr_own<&regs_t::srr1> : &h_mfspr_own<&regs_t::srr1>; break;
            case 314: h = write ? &h_mtspr_own<&regs_t::hsrr0> : &h_mfspr_own<&regs_t::hsrr0>; break;
            case 315: h = write ? &h_mtspr_own<&regs_t::hsrr1> : &h_mfspr_own<&regs_t::hsrr1>; break;
            case 272: case 273: case 274: case 275: index = static_cast<i32>(spr - 272), h = write ? &h_mtsprg : &h_mfsprg; break;
            case 304: case 305: index = static_cast<i32>(spr - 304), h = write ? &h_mthsprg : &h_mfhsprg; break;
            case 946: case 947: case 948: case 949: case 950: case 951:
                index = static_cast<i32>(spr - 946);
                h = !write ? &h_mftlba : spr == 949 ? &h_mttlba : spr == 947 ? &h_mttlb_index : nullptr;
                if (write && spr == 948) {
                    r3(f_rd(op), 0, 0);
                    c.fn = &h_mttlb_vpn;
                    out.extension.p.exit.next = static_cast<u32>(next_address(cia + 4));
                    out.uses_extension = true;
                    out.terminator = true;
                    return true;
                }
                break;
            case 1008: case 1009: case 1012: case 1017:
                index = spr == 1008 ? 0 : spr == 1009 ? 1 : spr == 1012 ? 4 : 6;
                h = write ? nullptr : &h_mfhid;
                break;
            case 318: h = write ? nullptr : &h_mfspr_shared<&core_shared::lpcr>; break;
            case 319: h = write ? nullptr : &h_mfspr_shared<&core_shared::lpidr>; break;
            case 921: h = write ? nullptr : &h_mfspr_shared<&core_shared::tscr>; break;
            case 922: h = write ? nullptr : &h_mfspr_shared<&core_shared::ttr>; break;
            default: break;
        }
        if (h) {
            r3(f_rd(op), 0, 0);
            c.p.r.imm = index;
            c.fn = h;
            return true;
        }
    }
    if (access_kind k; fault_map::available && access_of(id, k)) {
        // The interpreter's forms exactly: the update forms add to rA itself (no rA|0), and write
        // rA after rD.
        const bool zero = !k.update && f_ra(op) == 0;
        const form f = k.shape == 'd' ? (k.update ? F_DU : zero ? F_D0 : F_D) : (k.update ? F_XU : zero ? F_X0 : F_X);
        r3(f_rd(op), f_ra(op), f_rb(op));
        c.p.r.imm = k.ds ? static_cast<i16>(op & 0xfffc) : f_simm(op);
        handler h = nullptr;
        if (io) {
            // The extension cell (its address and refund) is filled in by build.
            out.uses_extension = true;
            if (!k.store) {
                if (k.size == 1) h = pick_io_load_form<1, false, false>(f, sf);
                else if (k.size == 2) h = k.rev ? pick_io_load_form<2, false, true>(f, sf)
                                       : k.sign ? pick_io_load_form<2, true, false>(f, sf) : pick_io_load_form<2, false, false>(f, sf);
                else if (k.size == 4) h = k.rev ? pick_io_load_form<4, false, true>(f, sf)
                                       : k.sign ? pick_io_load_form<4, true, false>(f, sf) : pick_io_load_form<4, false, false>(f, sf);
                else h = k.rev ? pick_io_load_form<8, false, true>(f, sf) : pick_io_load_form<8, false, false>(f, sf);
            } else {
                if (k.size == 1) h = pick_io_store_form<1, false>(f, sf);
                else if (k.size == 2) h = k.rev ? pick_io_store_form<2, true>(f, sf) : pick_io_store_form<2, false>(f, sf);
                else if (k.size == 4) h = k.rev ? pick_io_store_form<4, true>(f, sf) : pick_io_store_form<4, false>(f, sf);
                else h = k.rev ? pick_io_store_form<8, true>(f, sf) : pick_io_store_form<8, false>(f, sf);
            }
            c.fn = h;
            return h != nullptr;
        }
        if (!k.store) {
            if (k.size == 1) h = pick_load_form<1, false, false>(f, sf);
            else if (k.size == 2) h = k.rev ? pick_load_form<2, false, true>(f, sf)
                                   : k.sign ? pick_load_form<2, true, false>(f, sf) : pick_load_form<2, false, false>(f, sf);
            else if (k.size == 4) h = k.rev ? pick_load_form<4, false, true>(f, sf)
                                   : k.sign ? pick_load_form<4, true, false>(f, sf) : pick_load_form<4, false, false>(f, sf);
            else h = k.rev ? pick_load_form<8, false, true>(f, sf) : pick_load_form<8, false, false>(f, sf);
        } else {
            if (k.size == 1) h = pick_store_form<1, false>(f, sf);
            else if (k.size == 2) h = k.rev ? pick_store_form<2, true>(f, sf) : pick_store_form<2, false>(f, sf);
            else if (k.size == 4) h = k.rev ? pick_store_form<4, true>(f, sf) : pick_store_form<4, false>(f, sf);
            else h = k.rev ? pick_store_form<8, true>(f, sf) : pick_store_form<8, false>(f, sf);
        }
        c.fn = h;
        return h != nullptr;
    }
    // Branches end the block.
    if (id == op_id::b || id == op_id::bc || id == op_id::bclr || id == op_id::bcctr) {
        const bool lk = op & 1, aa = op & 2;
        const u64 next = next_address(cia + 4);
        u64 target = 0;
        if (id == op_id::b) {
            const u64 li = static_cast<u64>(static_cast<i64>(static_cast<i32>((op & 0x03fffffc) << 6) >> 6));
            target = next_address(aa ? li : cia + li);
        } else if (id == op_id::bc) {
            const u64 bd = static_cast<u64>(static_cast<i64>(static_cast<i16>(op & 0xfffc)));
            target = next_address(aa ? bd : cia + bd);
        }
        if ((next >> 32) || (target >> 32)) return false;
        out.extension.p.jump.target = static_cast<u32>(target);
        out.extension.p.jump.next = static_cast<u32>(next);
        out.uses_extension = out.terminator = true;
        // Rule 7: a static branch's link cells; a target in this instruction's own page links (the
        // same physical page, so the same block in every context, dropped with this one).
        static const bool no_links = test_env("XBOX360_CI_NO_LINKS") != nullptr;
        const auto link_init = [&](u64 to) { return !no_links && (to >> 12) == (cia >> 12) ? 0ull : 1ull; };
        out.link_init[0] = link_init(target);
        out.link_init[1] = link_init(next);
        c.p.bc.absolute = aa;
        if (id == op_id::b) {
            c.fn = keyed ? (lk ? &h_b<true, true> : &h_b<false, true>) : (lk ? &h_b<true, false> : &h_b<false, false>);
            out.links = 1;
            return true;
        }
        if (id == op_id::bc) out.links = 2;
        const u32 bo = (op >> 21) & 31, bi = (op >> 16) & 31;
        c.p.bc.field = static_cast<u8>(bi >> 2);
        c.p.bc.bit_shift = static_cast<u8>(3 - (bi & 3));
        const u32 kind = id == op_id::bc ? 0 : id == op_id::bclr ? 1 : 2;
        // bcctr that decrements CTR is an invalid form: the interpreter's.
        if (kind == 2 && !(bo & 4)) return false;
        c.fn = sf ? pick_bc_modes<true>(bo, kind, lk, keyed) : pick_bc_modes<false>(bo, kind, lk, false);
        return c.fn != nullptr;
    }
    const bool place = engine::in_place();
    // XBOX360_EXEC_CELLS=1 (a test switch): the register-only instructions below get their cell where chains do not go on in
    // place too; it continues the block (CI_NEXT2) unless the instruction changed the PC or a mode chains are entered by, and
    // only then needs going on in place (without it, the chain leaves there). With going on in place off on macOS they are
    // exits each (Mass Effect's icbi and tlbiel, Red Dead's FP and VMX). Off by default for now: it opens the same timing race
    // as going on in place and faults at the site (Skyrim stood still 1 of 6, Tomb Raider 1 of 4 at frame 2,775, 2026-12-24).
    static const bool exec_cells = test_env("XBOX360_EXEC_CELLS") && test_env("XBOX360_EXEC_CELLS")[0] == '1';
    if (!place && !exec_cells) return false;
    const auto whole = [&](handler h) {
        c.fn = h;
        c.p.raw = reinterpret_cast<u64>(e->exec);
        out.extension.p.jump.target = op;
        out.extension.p.jump.next = static_cast<u32>(cia);
        out.uses_extension = true;
    };
    const u32 primary = op >> 26;
    const bool memory = name.starts_with("lv") || name.starts_with("stv") || name.starts_with("lf") || name.starts_with("stf");
    if ((!memory && (primary == 4 || primary == 5 || primary == 6 || primary == 59 || primary == 63)) || id == op_id::icbi ||
        ((id == op_id::mtspr || id == op_id::mfspr) && spr == 22)) {
        whole(&h_exec);
        out.charge_back = true;
        return true;
    }
    if (!place) return false;
    // Those that change translations: the chain goes on from the next instruction as after a change of mode.
    if (id == op_id::tlbiel || id == op_id::tlbie || id == op_id::slbie || id == op_id::slbia || id == op_id::slbmte) {
        whole(&h_msr_leave);
        out.terminator = true;
        return true;
    }
    return false;
}
// The unit a load or store of the FPU's or VMX's needs, for its interpreter cell.
handler interp_cell(u32 op) {
    const op_entry *e = decode(op);
    const std::string_view name = e ? e->name : "";
    if (name.starts_with("lf") || name.starts_with("stf")) return &h_unit_memory<MSR_FP, VEC_FP_UNAVAILABLE>;
    if (name.starts_with("lv") || name.starts_with("stv")) return &h_unit_memory<MSR_VEC, VEC_VMX_UNAVAILABLE>;
    return &h_interp;
}
