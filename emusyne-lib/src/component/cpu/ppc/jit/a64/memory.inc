    // The effective address of an access into T0 (the whole 64 bits), its window offset into T1. `whole` false: T0 not wanted
    // after it (no update, nothing looks at the address's own bits), so that a 32-bit program's comes in one instruction, the
    // 32-bit forms leaving the upper half zero, and not two.
    void effective(u32 op, const access &k, bool whole = true) {
        const u32 ra = f_ra(op), rb = f_rb(op);
        const bool zero = !k.update && ra == 0;
        static const bool two = test_env("XBOX360_JIT_WHOLE_EA") != nullptr; // (a test's: as before 2026-12-28)
        if (!sf && !whole && !two) {
            if (k.indexed) {
                if (zero) a.uxtw(T1, R(rb));
                else a.add(T1, R(ra), R(rb), false);
                return;
            }
            const i64 d = k.ds ? static_cast<i16>(op & 0xfffc) : f_simm(op);
            if (zero) a.mov_imm(T1, static_cast<u32>(d));
            else if (!d) a.uxtw(T1, R(ra));
            else if (d > 0 && d < 4096) a.add_imm(T1, R(ra), static_cast<u32>(d), false);
            else if (d < 0 && d > -4096) a.sub_imm(T1, R(ra), static_cast<u32>(-d), false);
            else {
                a.mov_imm(T4, static_cast<u32>(d));
                a.add(T1, R(ra), T4, false);
            }
            return;
        }
        if (k.indexed) {
            const u32 b = R(rb);
            if (zero) a.mov(T0, b);
            else a.add(T0, R(ra), b);
        } else {
            const i64 d = k.ds ? static_cast<i16>(op & 0xfffc) : f_simm(op);
            if (zero) a.mov_imm(T0, static_cast<u64>(d));
            else add_const(T0, R(ra), d);
        }
        if (!sf) a.uxtw(T1, T0);
        else if (keyed) {
            // Keyed code's: below 4 GB as it is; above, its low word where the cached interpreter folds it (ci::folds has the
            // three forms and why: the chain folds, data relocation off, and a key alone, RAM's plain view, or its hashed or
            // encrypted one), else outside the window (as below).
            a.mov(T1, T0);
            a.lsr_imm(T2, T0, 32);
            const u32 low = a.cbz(T2, 0, true);
            std::vector<u32> outside, folds;
            a.ldr_off(T2, RS, L.rs_fold, 1);
            outside.push_back(a.cbz(T2));
            a.ldr_off(T2, CPU, L.msr, 8);
            outside.push_back(a.tbnz(T2, static_cast<u32>(std::countr_zero(MSR_DR))));
            a.mov_imm(T2, ~0xff'7fff'ffffull);
            a.tst(T0, T2);
            folds.push_back(a.b_cond(EQ));
            outside.push_back(a.tbz(T0, 63));
            a.tst_imm(T0, 0x7fff'ffff'e000'0000ull); // RAM's plain view
            folds.push_back(a.b_cond(EQ));
            a.mov_imm(T2, 0x7fff'fc00'8000'0000ull); // its hashed or encrypted view: bit 40 set
            a.tst(T0, T2);
            outside.push_back(a.b_cond(NE));
            folds.push_back(a.tbnz(T0, 40));
            for (const u32 from : outside) a.bind(from, a.pos());
            a.movz(T1, 1, 32);
            const u32 done = a.b();
            for (const u32 from : folds) a.bind(from, a.pos());
            a.uxtw(T1, T0);
            a.bind(done, a.pos());
            a.bind(low, a.pos());
        } else {
            // The address below 4 GB; above it, the window's never-mapped upper half (its start:
            // the access faults there as one above 4 GB). Three instructions, no branch.
            a.tst_imm(T0, 0xFFFFFFFF00000000ull);
            a.movz(T2, 1, 32);
            a.csel(T1, T0, T2, EQ);
        }
    }
    // An access's fault site. The FPRs and VRs the cache holds dirty stay in their NEON registers:
    // the site names their homes, and a fault writes them from the fault context's SIMD registers
    // (ci engine restore_vectors), so nothing is stored before the access (the owner, 2026-12-08).
    void note_site(u32 instruction) {
        site s{a.pos() * 4, static_cast<u16>(instruction), static_cast<u16>(seg), dirty, {}};
        std::memset(s.host, site::NONE, sizeof s.host);
        std::memcpy(s.host, host, sizeof host); // the GPRs' (this tier holds CR, LR, CTR and XER in memory)
        if (cr_pending >= 0) {
            // A lazy CR field: its byte from the fault context's CRSNAP (jit::site_cr).
            const u32 key = site::KEY_CR + static_cast<u32>(cr_pending);
            s.dirty |= 1ull << key;
            s.host[key] = site::COMPARE;
            site::compare k{};
            k.key = static_cast<u8>(key);
            k.a = static_cast<u8>(CRSNAP);
            k.is_signed = cr_pending_signed;
            k.nzcv = true;
            s.compares.push_back(k);
        }
        if (any_vdirty())
            for (u32 k = 0; k < VKEYS && s.vcount < VCOUNT; ++k)
                if (vdirty(k) && vr_host[k] != 0xff) {
                    s.vkey[s.vcount] = static_cast<u8>(k);
                    s.vhost[s.vcount] = vr_host[k];
                    ++s.vcount;
                }
        sites.push_back(s);
    }
