    // ---- Fault sites ----
    // Before an access's instruction: where each dirty piece of guest state is.
    void note_site(u32 instruction) {
        if (!final || (t.first && !t.sites_into)) return;
        packed_sites into{sites};
        const size_t start = sites.size();
        const u64 constants = s.dirty & s.known;
        into.put(packed_sites::head{s.dirty, a.pos(), static_cast<u16>(instruction), static_cast<u16>(seg), static_cast<u8>(std::popcount(constants)), 0, 0, 0});
        for (u64 left = s.dirty; left; left &= left - 1) {
            const u32 k = static_cast<u32>(std::countr_zero(left));
            into.put(constants & bit(k) ? site::CONSTANT : s.host[k]);
        }
        for (u64 left = constants; left; left &= left - 1) into.put(s.value[std::countr_zero(left)]);
        u8 compares = 0, fp_compares = 0, vectors = 0;
        struct place { u8 where, base; i32 disp; u64 v; };
        const auto resolve = [&](const ref &r) -> place {
            const auto home = [](const mem &m) { return place{site::HOME, m.base, m.disp, 0}; };
            if (r.kind == ref::CONST) return {site::CONSTANT, 0, 0, r.v};
            if (r.kind == ref::SLOT) return home(slot(r.n));
            if (r.n >= FPR) return s.vhost[r.n] != NOREG ? place{s.vhost[r.n], 0, 0, 0} : home(v_at(r.n));
            if (is_known(r.n)) return {site::CONSTANT, 0, 0, s.value[r.n]};
            return s.host[r.n] != NOREG ? place{s.host[r.n], 0, 0, 0} : home(gpr_at(r.n));
        };
        for (u32 f = 0; f < 9; ++f) {
            const field &c = s.cr[f];
            if (c.kind == field::MEM || c.kind == field::FCMP) continue;
            const place p = resolve(c.a), q = resolve(c.b);
            site::compare y;
            y.key = static_cast<u8>(site::KEY_CR + f);
            if (c.kind == field::VAL) y.a = y.b = site::CONSTANT, y.is_signed = true, y.ka = c.val == 4, y.kb = c.val == 8;
            else {
                y.a = p.where, y.b = q.where, y.is_signed = c.sign, y.word = c.word, y.ka = p.v, y.kb = q.v;
                y.base_a = p.base, y.base_b = q.base, y.disp_a = p.disp, y.disp_b = q.disp;
            }
            into.put(y), ++compares;
        }
        for (u32 f = 0; f < 9; ++f) {
            const field &c = s.cr[f];
            if (c.kind != field::FCMP) continue;
            const place p = resolve(c.a), q = resolve(c.b);
            into.put(site::fp_compare{static_cast<u8>(f), p.where, q.where, p.base, q.base, p.disp, q.disp}), ++fp_compares;
        }
        u8 held[16];
        for (u8 r = 0; r < 16; ++r)
            if (const u8 k = s.vkey_of[r]; k != NOREG && s.vis_dirty(k)) into.put(k), held[vectors++] = r;
        for (u8 i = 0; i < vectors; ++i) into.put(held[i]);
        packed_sites::head h;
        std::memcpy(&h, &sites[start], sizeof h);
        h.compares = compares, h.fp_compares = fp_compares, h.vectors = vectors;
        std::memcpy(&sites[start], &h, sizeof h);
    }

    // ---- Ways out ----
    // Code after the trace, from the state here. (Its label jumped to with nothing changed in between.)
    template<class F>
    cold &later(const F &f) {
        cold &c = final ? colds.add() : unkept;
        c.from.reset();
        if (final) c.st = s, c.seg = seg, c.now = now, c.cia = cia, c.f.set(f);
        return c;
    }
    label &make_label() {
        label &l = labels.add();
        l.reset();
        return l;
    }

    // All guest state into memory; what the registers hold stays (but CA's).
    void write_back() {
        scalar_mode();
        settle(0x1ff);
        for (u64 left = s.dirty; left; left &= left - 1) {
            const u32 k = static_cast<u32>(std::countr_zero(left));
            if (is_known(k)) store_known(k, s.value[k]);
            else store_key(k, s.host[k]);
            if (k == CA) unbind_key(k);
        }
        s.dirty = 0;
        for (u8 r = 4; r < 16; ++r)
            if (const u8 k = s.vkey_of[r]; k != NOREG && s.vis_dirty(k)) vstore_key(k, r), s.vset_dirty(k, false);
    }
    // After a call: no register holds anything (constants stand where the call writes no general register).
    void forget(bool constants) {
        state fresh;
        fresh.mxcsr_saved = s.mxcsr_saved;
        if (constants) {
            fresh.known = s.known, fresh.upper_zero = s.upper_zero & s.known;
            std::memcpy(fresh.value, s.value, sizeof s.value);
        }
        s = fresh;
    }
    void store_budget() {
        if (!free) a.store(true, at(RS, L.rs_budget), BUD);
    }
    void leave() {
        store_budget();
        a.jmp_to(a.k64(reinterpret_cast<u64>(ret_stub())));
    }
    // LR = the next instruction's address, with the PC's key in keyed code.
    void set_link(u64 next) {
        if (!t.keyed) return set_known(LR, next);
        const u8 d = def(LR);
        a.mov(false, d, at(CPU, L.pc + 4));
        a.shi(SHL, true, d, 32);
        a.alui(OR, true, d, static_cast<i32>(next));
    }
    void store_pc(u64 pc) {
        if (t.keyed) a.store_imm(false, at(CPU, L.pc), static_cast<i32>(pc)); // the low word: the key above it stays
        else if (fits32(static_cast<i64>(pc))) a.store_imm(true, at(CPU, L.pc), static_cast<i32>(pc));
        else a.mov_imm_flags(RAX, pc), a.store(true, at(CPU, L.pc), RAX);
    }
    void leave_with(u8 exit, u64 pc) {
        store_pc(pc);
        a.store_imm8(at(RS, L.rs_exit), exit);
        leave();
    }
    // The fixed clock's charge back for the instruction at `index` and all after it.
    void refund(u32 index) {
        if (seg >= counts.size() || counts[seg] <= index) return;
        const i32 left = static_cast<i32>(counts[seg] - index);
        if (!free) a.alui(ADD, true, BUD, left);
        else if (block_count) a.alui(ADD, true, at(RS, L.rs_count), left);
    }
    // To a record of the CI's by its P, everything written back and the pc stored.
    void go_through(void *p) {
        store_budget();
        a.mov_imm(RCX, reinterpret_cast<u64>(p));
        a.mov(true, WIN, at(RCX, static_cast<u32>(-16)));
        a.jmp_to(at(RCX, static_cast<u32>(-8)));
    }
    // An interrupt let through, perhaps: taken where it is, natively where the machine lets native code ask for it.
    void leave_ee(u64 pc) {
        if (free && native_modes()) {
            a.store_imm8(at(CPU, L.irq_hint), 1);
            full_pc(RDX, pc);
            a.mov(true, RCX, at(CPU, L.msr));
            return enter_mode();
        }
        if (!L.go_ee) return leave_with(L.exit_ee, pc);
        store_pc(pc);
        go_through(L.go_ee);
    }
    // ---- Mode changes ----
    bool native_modes() const { return L.modes && (!free || word_kicks) && mode_stub(L); }
    // `pc` as the PC holds it: with its key in keyed code.
    void full_pc(u8 to, u64 pc) {
        if (!t.keyed) return a.mov_imm_flags(to, pc);
        a.mov(false, to, at(CPU, L.pc + 4));
        a.shi(SHL, true, to, 32);
        a.alui(OR, true, to, static_cast<i32>(pc));
    }
    // On at the PC in rdx with the MSR in rcx, everything written back.
    void enter_mode() {
        store_budget();
        a.jmp_to(a.k64(reinterpret_cast<u64>(mode_stub(L))));
    }
    // mtmsr and mtmsrd (L=0): on in this trace where only EE and RI change, else in the new mode.
    result write_msr(u32 from, bool whole, u32 index) {
        constexpr u32 EE_RI = static_cast<u32>(MSR_EE | MSR_RI);
        if (!native_modes() || (t.keyed && next_address() >> 31)) return result::end_before;
        const u8 x = use(from);
        a.mov(true, RAX, at(CPU, L.msr));
        if (whole) a.mov(true, RCX, x);
        else { // the low word alone
            a.mov(true, RDX, RAX);
            a.shi(SHR, true, RDX, 32), a.shi(SHL, true, RDX, 32);
            a.mov(false, RCX, x);
            a.alu(OR, true, RCX, RDX);
        }
        a.store(true, at(CPU, L.msr), RCX);
        a.alu(XOR, true, RAX, RCX);
        a.alui(AND, true, RAX, static_cast<i32>(~EE_RI));
        a.jcc(CC_NE, later([this, index] {
                         refund(index + 1), write_back();
                         full_pc(RDX, next_address());
                         a.mov(true, RCX, at(CPU, L.msr));
                         enter_mode();
                     }).from);
        cold &c = later([this, index] { refund(index + 1), write_back(), leave_ee(next_address()); });
        a.testi(false, RCX, static_cast<u32>(MSR_EE));
        if (!L.irq_hint) return a.jcc(CC_NE, c.from), result::done;
        const u32 closed = a.jcc8(CC_E);
        a.op(0, 0, 0x80, false, CMP, at(CPU, L.irq_hint), 1), a.put8(0);
        a.jcc(CC_NE, c.from);
        a.bind8(closed);
        return result::done;
    }
    // The CI's dispatch: the aperture's record for the pc in rax (its low word).
    void dispatch_tail() {
        store_budget();
        a.mov(true, RCX, at(AP, RAX, 1, 0));
        a.mov(true, WIN, at(RCX, static_cast<u32>(-16)));
        a.jmp_to(at(RCX, static_cast<u32>(-8)));
    }
    // XBOX360_JIT_X64_EXITS=1 (a measurement): each way out counted as it is taken, by where it goes; the report at the end.
    void count_exit(u64 target, bool dynamic) {
        if (!final || !exit_census()) return;
        u32 from = 0, to = ~0u, n = 0;
        for (const auto &sg : t.segments)
            for (size_t i = 0; i < sg.words.size(); ++i, ++n) {
                const u64 at = sg.ea + 4 * i;
                if (at == cia) from = n;
                if (at == target && !dynamic) to = n;
            }
        const u32 kind = dynamic ? exit_counts::DYNAMIC : to == 0 ? exit_counts::START : to != ~0u && to > from ? exit_counts::AHEAD : to != ~0u ? exit_counts::BEHIND
                         : (target >> 12) == (trace_start >> 12) ? exit_counts::NEAR : exit_counts::FAR;
        a.mov_imm(RAX, reinterpret_cast<u64>(exits_taken(trace_start, dynamic ? cia : target, kind)));
        a.alui(ADD, true, at(RAX, 0), 1);
    }
    // To a constant address, everything written back; a block in the trace's first page linked straight to, and one in another where
    // the engine follows its page (trace::far_exits).
    // `absolute`: an absolute branch's target, which has no key: the PC's goes.
    void dispatch(u64 target, bool absolute = false) {
        note_calls();
        count_exit(target, false);
        const bool near = (target >> 12) == (trace_start >> 12);
        const auto far = near ? t.far_exits.end() : std::find_if(t.far_exits.begin(), t.far_exits.end(), [&](const auto &e) { return e.first == target; });
        const bool links_there = linking && final && (near || far != t.far_exits.end());
        // The PC for the aperture's way alone: the block a link enters has its address in the header before its code, for the one
        // thing there that asks before it writes the PC itself, its entry's guard (on_guard). A keyed exit writes it for its key.
        // XBOX360_JIT_LINKS_WRITE_PC=1 (a test switch): before every exit.
        static const bool always = test_env("XBOX360_JIT_LINKS_WRITE_PC") != nullptr;
        const bool late = links_there && !t.keyed && !always;
        if (absolute && t.keyed) a.store_imm(true, at(CPU, L.pc), static_cast<i32>(target));
        else if (!late) store_pc(target);
        if (links_there) {
            while ((a.pos() + 1) % 4) a.nops(4 - (a.pos() + 1) % 4);
            a.put8(0xe9);
            links.push_back({a.pos(), target, near ? (t.segments[0].physical & ~0xfffu) | static_cast<u32>(target & 0xfff) : far->second});
            a.put32(0); // to the next instruction until linked
        }
        if (late) store_pc(target);
        a.mov_imm_flags(RAX, target & 0xffffffffull);
        dispatch_tail();
    }
    // To the address in rdx, everything written back.
    void dispatch_dynamic(bool returns = false) {
        note_calls();
        count_exit(0, true);
        a.store(true, at(CPU, L.pc), RDX);
        a.mov(sf, RAX, RDX);
        if (sf) {
            a.mov(true, RCX, RDX);
            a.shi(SHR, true, RCX, 32);
            a.jcc(CC_NE, later([this] {
                if (t.keyed) { // a key: dropped, where the chain folds PCs
                    label &out = make_label();
                    a.op(0, 0, 0x80, false, CMP, at(RS, L.rs_fold_pc), 1), a.put8(0);
                    a.jcc(CC_E, out);
                    a.mov(true, RCX, a.k64(~0xff'7fff'ffffull));
                    a.test(true, RCX, RDX);
                    a.jcc(CC_NE, out);
                    a.mov(false, RAX, RDX);
                    dispatch_tail();
                    a.bind(out);
                }
                if (L.go_pc64) go_through(L.go_pc64);
                else a.store_imm8(at(RS, L.rs_exit), L.exit_pc64), leave();
            }).from);
        }
        if (returns && L.notes && !t.keyed) return_tail();
        else dispatch_tail();
    }
    // A return, everything written back and its pc in rax: by the newest note where that is this place's (core::notes).
    void return_tail() {
        store_budget();
        a.lea(true, R8, at(AP, RAX, 1, 0));
        a.movzx8(R10, at(CPU, L.note_at));
        a.alu(CMP, true, R8, at(CPU, R10, 0, static_cast<i32>(L.notes)));
        const u32 same = a.jcc8(CC_E);
        a.mov(true, RCX, at(R8));
        a.mov(true, WIN, at(RCX, static_cast<u32>(-16)));
        a.jmp_to(at(RCX, static_cast<u32>(-8)));
        a.bind8(same);
        if (final && exit_census()) {
            a.mov_imm(RCX, reinterpret_cast<u64>(exits_taken(trace_start, cia, exit_counts::NOTED)));
            a.alui(ADD, true, at(RCX, 0), 1);
        }
        a.mov(true, R9, at(CPU, R10, 0, static_cast<i32>(L.notes + 8)));
        a.lea(false, R10, at(R10, static_cast<u32>(-16)));
        a.store8(at(CPU, L.note_at), R10);
        if (notes_checked()) {
            // The code there against the aperture's: the same, not linked yet, or another (its place kept, and by the aperture).
            a.mov(true, RCX, at(R8));
            a.mov(true, R8, at(RCX, static_cast<u32>(-8)));
            a.mov_imm(R10, reinterpret_cast<u64>(&note_checks));
            a.alu(CMP, true, R8, R9);
            const u32 other = a.jcc8(CC_NE);
            a.alui(ADD, true, at(R10, 0), 1), a.jmp_to(R9);
            a.bind8(other);
            a.mov_imm(R11, reinterpret_cast<u64>(by_table_stub()));
            a.alu(CMP, true, R9, R11);
            const u32 wrong = a.jcc8(CC_NE);
            a.alui(ADD, true, at(R10, 8), 1), a.jmp_to(R9);
            a.bind8(wrong);
            // (The aperture's not native code: the CI's cells, or nothing there now.)
            a.mov(true, R11, R8), a.alu(XOR, true, R11, R9), a.shi(SHR, true, R11, 36);
            const u32 native = a.jcc8(CC_E);
            a.alui(ADD, true, at(R10, 48), 1), a.jmp_to(R9);
            a.bind8(native);
            a.alui(ADD, true, at(R10, 16), 1), a.store(true, at(R10, 24), RAX), a.store(true, at(R10, 32), R9), a.store(true, at(R10, 40), R8);
            a.jmp_to(at(RCX, static_cast<u32>(-8)));
            return;
        }
        a.jmp_to(R9);
    }
    // A call from here, the instruction after it where its caller goes on: known till the trace leaves or comes back.
    void called(u64 next) {
        if (!L.notes || t.keyed || (next >> 12) != (cia >> 12) || ((next >> 12) != (trace_start >> 12) && !t.mappings_followed)) return;
        if (s.calls_n == std::size(s.calls)) std::copy(s.calls + 1, s.calls + s.calls_n, s.calls), --s.calls_n;
        const trace_segment &sg = t.segments[seg];
        s.calls[s.calls_n++] = {next, sg.physical + static_cast<u32>(next - sg.ea)};
    }
    void came_back(u64 to) {
        if (s.calls_n && s.calls[s.calls_n - 1].ea == to) --s.calls_n;
    }
    // Those calls' notes, everything written back (rdx kept): each its place in the aperture and the host code there, which is by the
    // aperture until the engine links it.
    void note_calls() {
        for (u32 i = 0; i < s.calls_n; ++i) {
            const auto &[ea, physical] = s.calls[i];
            a.mov_imm(R8, ea);
            a.lea(true, R8, at(AP, R8, 1, 0));
            if (linking && final) {
                while ((a.pos() + 3) % 4) a.nops(4 - (a.pos() + 3) % 4);
                a.put8(0x4c), a.put8(0x8d), a.put8(0x0d); // lea r9, [rip + ...]
                links.push_back({a.pos() | native_block::link::NOTE, ea, physical});
                a.put32(0);
            } else a.mov_imm(R9, reinterpret_cast<u64>(by_table_stub()));
            a.movzx8(R10, at(CPU, L.note_at));
            a.alui(ADD, false, R10, 16), a.alui(AND, false, R10, 16 * (core::NOTES - 1));
            a.store8(at(CPU, L.note_at), R10);
            a.store(true, at(CPU, R10, 0, static_cast<i32>(L.notes)), R8);
            a.store(true, at(CPU, R10, 0, static_cast<i32>(L.notes + 8)), R9);
        }
        s.calls_n = 0;
    }
    void exit_to(u64 target, bool absolute = false) { write_back(), dispatch(target, absolute); }
    // Out at `pc` for the loop, the charge from `index` on given back.
    void out(u8 exit, u64 pc, u32 index) { refund(index), write_back(), leave_with(exit, pc); }
    u64 next_address() const { return sf ? cia + 4 : ((cia + 4) & 0xffffffffull); }

    // A call into C, its arguments set after everything was written back. The result in rax.
    void call(const void *f) {
        store_budget();
        a.alui(SUB, true, RSP, 40);
        a.mov_imm(RAX, reinterpret_cast<u64>(f));
        a.call(RAX);
        a.alui(ADD, true, RSP, 40);
        if (!free) a.mov(true, BUD, at(RS, L.rs_budget));
    }
    // A call that reads and writes no guest register, those cached in registers a callee may change kept over it.
    void call_keeping(const void *f) {
        const bool vector = s.vmx_mode;
        scalar_mode();
        a.alui(SUB, true, RSP, 104);
        for (u8 r = R8; r <= R11; ++r)
            if (s.key_of[r] != NOREG) a.store(true, at(RSP, 32 + 8 * (r - R8)), r);
        for (u8 x = 4; x < 6; ++x)
            if (s.vkey_of[x] != NOREG) a.vstore(at(RSP, 64 + 16 * (x - 4)), x);
        store_budget();
        a.mov_imm(RAX, reinterpret_cast<u64>(f));
        a.call(RAX);
        for (u8 r = R8; r <= R11; ++r)
            if (s.key_of[r] != NOREG) a.mov(true, r, at(RSP, 32 + 8 * (r - R8)));
        for (u8 x = 4; x < 6; ++x)
            if (s.vkey_of[x] != NOREG) a.vload(x, at(RSP, 64 + 16 * (x - 4)));
        a.alui(ADD, true, RSP, 104);
        if (!free) a.mov(true, BUD, at(RS, L.rs_budget));
        if (vector) vector_mode();
    }
    // Where the machine says this thread's sibling on its host thread has work (core::spin_yield), out at `pc`.
    void hand_over(u64 pc) {
        if (!L.spin_yield) return;
        a.op(0, 0, 0x80, false, CMP, at(CPU, L.spin_yield), 1), a.put8(1);
        a.jcc(CC_E, later([this, pc] {
                        a.store_imm8(at(CPU, L.spin_yield), 2);
                        write_back();
                        leave_with(L.exit_event, pc);
                    }).from);
    }
