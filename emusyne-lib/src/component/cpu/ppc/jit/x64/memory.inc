    // ---- Addresses ----
    // The window's memory at (rA or 0) + (rB or a displacement), aligned down to `align`. rcx (and in 64-bit mode rax)
    // scratch. `low`: the address's low four bits into edx.
    mem window(int ra, int rb, i64 disp, u32 align = 1, bool low = false) {
        if (segment) return in_segment(ra, rb, disp, align, low);
        if (rb >= 0 && is_known(static_cast<u32>(rb))) touch(static_cast<u32>(rb)), disp = static_cast<i64>(s.value[rb]), rb = -1;
        if (ra < 0 && rb >= 0) ra = rb, rb = -1; // (rA 0: the index by itself)
        if (ra >= 0 && is_known(static_cast<u32>(ra)) && (rb < 0 || fits32(static_cast<i64>(s.value[ra])))) {
            touch(static_cast<u32>(ra));
            disp += static_cast<i64>(s.value[ra]), ra = rb, rb = -1;
        }
        if (ra < 0) {
            const u64 ea = static_cast<u64>(disp);
            if (low) a.mov_imm_flags(RDX, ea & 15);
            if (t.keyed && ea >> 32) {
                a.mov_imm_flags(RCX, ea & ~static_cast<u64>(align - 1));
                fold_key();
                return at(WIN, RCX, 0, 0);
            }
            const u64 off = (sf ? (ea >> 32 ? ABOVE_4GB : ea) : (ea & 0xffffffffull)) & ~static_cast<u64>(align - 1);
            if (fits32(static_cast<i64>(off))) return at(WIN, static_cast<u32>(off));
            a.mov_imm_flags(RCX, off);
            return at(WIN, RCX, 0, 0);
        }
        const u8 x = use(static_cast<u32>(ra));
        if (rb < 0 && align == 1 && !low && upper(static_cast<u32>(ra)) && disp >= 0 && fits32(disp)) return at(WIN, x, 0, static_cast<i32>(disp));
        if (rb >= 0) a.lea(sf, RCX, at(x, use(static_cast<u32>(rb)), 0, 0));
        else if (!fits32(disp)) a.mov_imm(RCX, static_cast<u64>(disp)), a.alu(ADD, sf, RCX, x);
        else if (disp) a.lea(sf, RCX, at(x, static_cast<u32>(disp)));
        else a.mov(sf, RCX, x);
        if (low) a.mov(false, RDX, RCX), a.alui(AND, false, RDX, 15);
        if (align > 1) a.alui(AND, sf, RCX, -static_cast<i32>(align));
        if (t.keyed) fold_key();
        else if (sf) {
            a.mov(false, RAX, RCX);
            a.alu(CMP, true, RAX, RCX);
            a.cmov(CC_NE, true, RCX, a.k64(ABOVE_4GB));
        }
        return at(WIN, RCX, 0, 0);
    }
    // The same where the window is a segment's base (window_segment.h): the address as it is, its 32-bit sum the processor's.
    mem in_segment(int ra, int rb, i64 disp, u32 align, bool low) {
        const auto known = [&](int r) { return r >= 0 && is_known(static_cast<u32>(r)); };
        for (int *const r : {&ra, &rb})
            if (known(*r)) touch(static_cast<u32>(*r)), disp += static_cast<i64>(s.value[*r]), *r = -1;
        if (ra < 0) ra = rb, rb = -1;
        mem m;
        m.disp = static_cast<i32>(static_cast<u32>(disp)), m.seg = segment;
        if (ra >= 0) m.base = use(static_cast<u32>(ra));
        if (rb >= 0) m.index = use(static_cast<u32>(rb));
        if (ra < 0) {
            if (low) a.mov_imm_flags(RDX, static_cast<u32>(m.disp) & 15);
            m.disp &= -static_cast<i32>(align);
            return m;
        }
        if (!low && align == 1) return m;
        m.seg = 0;
        a.lea(false, RCX, m);
        if (low) a.mov(false, RDX, RCX), a.alui(AND, false, RDX, 15);
        if (align > 1) a.alui(AND, false, RCX, -static_cast<i32>(align));
        m = at(RCX), m.seg = segment;
        return m;
    }
    // An access's own host address into a register.
    void host_address(u8 to, const mem &m) {
        if (!m.seg) return a.lea(true, to, m);
        mem plain = m;
        plain.seg = 0;
        if (m.base == NOREG) a.mov_imm_flags(to, static_cast<u32>(m.disp));
        else a.lea(false, to, plain);
        a.alu(ADD, true, to, at(RS, L.rs_window));
    }
    // Keyed code's data address in rcx (rax spent), above 4 GB: its low word where the cached interpreter folds it (folds() in
    // ppc_ci.cpp has the three forms and why), else outside the window.
    void fold_key() {
        label &back = make_label();
        a.mov(false, RAX, RCX);
        a.alu(CMP, true, RAX, RCX);
        a.jcc(CC_NE, later([this, &back] {
                         label &folds = make_label(), &outside = make_label();
                         a.op(0, 0, 0x80, false, CMP, at(RS, L.rs_fold), 1), a.put8(0);
                         a.jcc(CC_E, outside);
                         a.testi(false, at(CPU, L.msr), static_cast<u32>(MSR_DR));
                         a.jcc(CC_NE, outside);
                         a.mov(true, RAX, a.k64(~0xff'7fff'ffffull));
                         a.test(true, RAX, RCX);
                         a.jcc(CC_E, folds);
                         a.test(true, RCX, RCX);
                         a.jcc(CC_NS, outside);
                         a.mov(true, RAX, a.k64(0x7fff'ffff'e000'0000ull)); // RAM's plain view
                         a.test(true, RAX, RCX);
                         a.jcc(CC_E, folds);
                         a.mov(true, RAX, a.k64(0x7fff'fc00'8000'0000ull)); // its hashed or encrypted view: bit 40 set
                         a.test(true, RAX, RCX);
                         a.jcc(CC_NE, outside);
                         a.mov(true, RAX, RCX);
                         a.shi(SHR, true, RAX, 40);
                         a.testi(false, RAX, 1);
                         a.jcc(CC_NE, folds);
                         a.bind(outside);
                         a.mov(true, RCX, a.k64(ABOVE_4GB));
                         a.jmp(back);
                         a.bind(folds);
                         a.alui(AND, false, RCX, 0x7fffffff);
                         a.jmp(back);
                     }).from);
        a.bind(back);
    }
    // An update form's rA, after its access.
    void update_base(u32 ra, int rb, i64 disp) {
        if (rb < 0 && is_known(ra)) return set_known(ra, s.value[ra] + static_cast<u64>(disp));
        const u8 x = use(ra), y = rb >= 0 ? use(static_cast<u32>(rb)) : NOREG, d = def(ra);
        if (rb >= 0) a.alu(ADD, true, d, y);
        else if (disp) a.alui(ADD, true, d, static_cast<i32>(disp));
        (void)x;
    }

    result access(u32 op, const access_desc &k, u32 index) {
        const u32 rd = f_rd(op), ra = f_ra(op), rb = f_rb(op);
        const int base = !k.update && ra == 0 ? -1 : static_cast<int>(ra), idx = k.indexed ? static_cast<int>(rb) : -1;
        const i64 disp = k.indexed ? 0 : k.ds ? static_cast<i16>(op & 0xfffc) : f_simm(op);
        if (k.store) {
            const bool zero = is_known(rd) && !s.value[rd] && k.size >= 4;
            const u8 v = zero ? NOREG : use(rd);
            const mem m = window(base, idx, disp);
            note_site(index);
            if (zero) touch(rd), a.store_imm(k.size == 8, m, 0);
            else if (k.size == 1) a.store8(m, v);
            else if (!k.rev) a.movbe_store(k.size, m, v);
            else if (k.size == 2) a.store16(m, v);
            else a.store(k.size == 8, m, v);
        } else {
            const mem m = window(base, idx, disp);
            const bool index_goes = k.update && k.indexed && rb == rd;
            if (index_goes) a.lea(true, RDX, at(use(ra), use(rb), 0, 0));
            const u8 d = pick(rd);
            note_site(index);
            if (k.size == 1) a.movzx8(d, m);
            else if (k.size == 2) {
                a.movzx16(d, m);
                if (!k.rev) a.ror16_8(d);
                if (k.sign) a.movsx16(d, d);
            } else {
                if (k.rev) a.mov(k.size == 8, d, m);
                else a.movbe_load(k.size, d, m);
                if (k.sign && k.size == 4) a.movsxd(d, d);
            }
            commit(rd, d, !k.sign && k.size < 8);
            if (index_goes) return a.mov(true, def(ra), RDX), result::done;
        }
        if (k.update) update_base(ra, idx, disp);
        return result::done;
    }

    // ---- Devices ----
    // A device's access: the machine's helper, the guest registers in memory. Free running, a register the machine keeps
    // in host memory (io_spec) read or written here where the address is the one it was specialized at; elsewhere the
    // helper, after the trace.
    result device(u32 op, u32 index) {
        access_desc k;
        if (!L.io_access || !describe_access(op, k)) return result::end_before;
        const u32 rd = f_rd(op), ra = f_ra(op), rb = f_rb(op);
        const io_spec spec = cur_spec;
        const auto offset_of = [&](const void *p) -> i64 {
            return p ? static_cast<i64>(static_cast<const u8 *>(p) - static_cast<const u8 *>(spec.word)) : -1;
        };
        const i64 off_check = offset_of(spec.check), off_tally = offset_of(spec.tally);
        const bool block_ok = (spec.kind == io_spec::READ || (off_check >= 0 && off_check < 4096 && off_check % 8 == 0)) &&
                              (!spec.tally || (off_tally >= 0 && off_tally < 4096 && off_tally % 4 == 0)) &&
                              ((spec.kind != io_spec::ACK && spec.kind != io_spec::EOI) || spec.tally);
        const bool shape_ok = spec.kind == io_spec::READ  ? !k.store
                              : spec.kind == io_spec::ACK ? !k.store && !k.rev && !k.sign && k.size == 8
                                                          : k.store && !k.rev && k.size == 8;
        const bool fast = free && spec.kind != io_spec::NONE && shape_ok && block_ok && !(spec.ea >> 32) &&
                          (spec.count == 1 || std::has_single_bit(spec.ea_stride));
        const auto call_machine = [this, op, k, index] {
            write_back();
            a.lea(true, RCX, at(CPU)), a.mov(true, RDX, RS), a.mov_imm(R8, io_shape(op, k, sf));
            call(io_access_entry(L));
            a.test(false, RAX, RAX);
            a.jcc(CC_E, later([this, index] { refund(index), leave_with(L.exit_interp, cia); }).from);
        };
        if (!fast) {
            call_machine();
            forget(true);
            if (!k.store) s.known &= ~bit(rd), s.upper_zero &= ~bit(rd);
            if (k.update) s.known &= ~bit(ra), s.upper_zero &= ~bit(ra);
            return result::done;
        }
        const int base = !k.update && ra == 0 ? -1 : static_cast<int>(ra), idx = k.indexed ? static_cast<int>(rb) : -1;
        const i64 disp = k.indexed ? 0 : k.ds ? static_cast<i16>(op & 0xfffc) : f_simm(op);
        label &resume = make_label();
        const size_t after = kept.size();
        kept.add() = {};
        // Everything the access takes a register for, before the path to the machine's copy of the state.
        const u8 x = base >= 0 ? use(static_cast<u32>(base)) : NOREG, y = idx >= 0 ? use(static_cast<u32>(idx)) : NOREG;
        const u8 v = k.store ? use(rd) : pick(rd), tmp = alloc();
        if (k.update) before_write(ra);
        cold &machine = later([this, call_machine, after, &resume] {
            call_machine();
            // What the trace holds in registers after the access, from memory.
            s = kept[after];
            const bool vector = s.vmx_mode;
            s.vmx_mode = false;
            for (u8 r = 0; r < 16; ++r)
                if (const u8 key = s.key_of[r]; key != NOREG) {
                    if (is_known(key)) a.mov_imm(r, s.value[key]);
                    else load_key(key, r);
                }
            for (u8 r = 4; r < 16; ++r)
                if (s.vkey_of[r] != NOREG) vload_key(s.vkey_of[r], r);
            if (vector) vector_mode();
            a.jmp(resume);
        });
        // The address into rcx, checked; the register's word in rdx; which of a run of them stays in tmp.
        if (x == NOREG && y == NOREG) a.mov_imm(RCX, static_cast<u64>(disp));
        else if (x != NOREG && y != NOREG) a.lea(sf, RCX, at(x, y, 0, 0));
        else if (y != NOREG) a.mov(sf, RCX, y);
        else a.lea(sf, RCX, at(x, static_cast<u32>(disp)));
        if (!sf && x == NOREG && y == NOREG) a.mov(false, RCX, RCX);
        a.mov_imm(RAX, spec.ea);
        if (spec.count > 1) {
            a.alu(SUB, true, RCX, RAX);
            a.alui(CMP, true, RCX, static_cast<i32>(spec.count * spec.ea_stride));
            a.jcc(CC_AE, machine.from);
            a.testi(false, RCX, spec.ea_stride - 1);
            a.jcc(CC_NE, machine.from);
            a.shi(SHR, false, RCX, static_cast<u32>(std::countr_zero(spec.ea_stride)));
            a.mov(false, tmp, RCX);
            a.imuli(true, RDX, RCX, static_cast<i32>(spec.word_stride));
            a.mov_imm(RAX, reinterpret_cast<u64>(spec.word));
            a.alu(ADD, true, RDX, RAX);
        } else {
            a.alu(CMP, true, RCX, RAX);
            a.jcc(CC_NE, machine.from);
            a.mov_imm(RDX, reinterpret_cast<u64>(spec.word));
        }
        const mem word = at(RDX, 0), check = at(RDX, static_cast<u32>(off_check)), tally = at(RDX, static_cast<u32>(off_tally));
        // The highest pending vector's bit number into eax; `none` where there is none.
        const auto highest = [&](bool skip_zero, label &none) {
            a.mov(true, RAX, check);
            a.mov(true, RCX, RAX), a.shi(SHR, true, RCX, 32), a.not_(false, RCX);
            a.alu(AND, false, RAX, RCX);
            if (skip_zero) a.alui(AND, false, RAX, -2);
            a.test(false, RAX, RAX);
            a.jcc(CC_E, none);
            a.lzcnt(false, RAX, RAX), a.alui(XOR, false, RAX, 31);
        };
        const auto end_of_interrupt = [&] {
            a.alui(CMP, false, tally, 0);
            a.jcc(CC_E, machine.from);
            a.alui(SUB, false, tally, 1);
        };
        if (spec.kind == io_spec::READ) {
            a.mov(k.size == 8, v, word);
            if (k.rev) a.bswap(k.size == 8, v);
            if (k.sign && k.size == 4) a.movsxd(v, v);
            commit(rd, v, !k.sign && k.size == 4);
        } else if (spec.kind == io_spec::ACK) {
            label &none = make_label(), &done = make_label();
            highest(true, none);
            a.movzx8(tmp, word);
            a.mov(false, RCX, RAX), a.shi(SHL, false, RCX, 2);
            a.alu(CMP, false, RCX, tmp);
            a.jcc(CC_BE, none);
            a.mov_imm(tmp, 1), a.shlx(false, tmp, tmp, RAX), a.not_(false, tmp);
            a.lock_alu(AND, false, check, tmp);
            a.alui(ADD, false, tally, 1);
            a.jmp(done);
            a.bind(none);
            a.mov_imm(RCX, 0x7c);
            a.bind(done);
            a.mov(false, v, RCX);
            commit(rd, v, true);
        } else if (spec.kind == io_spec::EOI) {
            end_of_interrupt();
        } else {
            if (spec.tally) end_of_interrupt();
            label &none = make_label();
            highest(false, none);
            a.shi(SHL, false, RAX, 2);
            a.movzx8(RCX, v);
            a.alu(CMP, false, RAX, RCX);
            // An interrupt let through: the write, the thread's version one up, and out after the instruction to take it.
            a.jcc(CC_A, later([this, spec, k, ra, idx, disp, v, tmp] {
                            a.store(true, at(RDX, 0), v);
                            a.mov_imm(RAX, reinterpret_cast<u64>(spec.signal));
                            if (spec.count > 1) a.lea(true, RAX, at(RAX, tmp, 2, 0));
                            a.put8(0xf0), a.alui(ADD, false, at(RAX, 0), 1);
                            if (k.update) update_base(ra, idx, disp);
                            write_back();
                            leave_ee(next_address());
                        }).from);
            a.bind(none);
            a.store(true, word, v);
        }
        if (k.update) update_base(ra, idx, disp);
        a.bind(resume);
        kept[after] = s;
        return result::done;
    }

    // ---- The reservation ----
    result reservation(u32 op, op_id id, u32 index) {
        if (PPC::reserve_check()) return result::end_before;
        const u32 rd = f_rd(op), ra = f_ra(op), rb = f_rb(op);
        const bool dword = id == op_id::ldarx || id == op_id::stdcx_rc, load = id == op_id::lwarx || id == op_id::ldarx;
        const int base = ra ? static_cast<int>(ra) : -1;
        // The address as the reservation keeps it: in the mode's width.
        const auto key_into = [&](u8 to) {
            if (base >= 0) a.lea(sf, to, at(use(ra), use(rb), 0, 0));
            else a.mov(sf, to, use(rb));
        };
        if (load) {
            key_into(RDX);
            const mem m = window(base, static_cast<int>(rb), 0);
            const u8 d = pick(rd);
            note_site(index);
            a.movbe_load(dword ? 8 : 4, d, m);
            commit(rd, d, !dword);
            a.store(true, at(CPU, L.reserve_ea), RDX);
            a.store(true, at(CPU, L.reserve_value), d);
            a.store_imm8(at(CPU, L.reserved), 1);
            return result::done;
        }
        // (Every register before the first branch: an eviction's store must not be on one path alone.)
        const u8 v = use(rd), stored = alloc(), value = alloc();
        key_into(RDX);
        const mem m = window(base, static_cast<int>(rb), 0);
        label &fail = make_label();
        a.mov_imm(stored, 0);
        a.op(0, 0, 0x80, false, CMP, at(CPU, L.reserved), 1), a.put8(0);
        a.jcc(CC_E, fail);
        a.alu(CMP, true, RDX, at(CPU, L.reserve_ea));
        a.jcc(CC_NE, fail);
        a.movbe_load(dword ? 8 : 4, RAX, at(CPU, L.reserve_value));
        a.mov(dword, value, v), a.bswap(dword, value);
        note_site(index);
        a.lock_cmpxchg(dword, m, value);
        a.setcc(CC_E, stored);
        a.bind(fail);
        if (wakes) {
            // A thread parked on a polled word is woken (PPC::store_wake), while any is.
            label &resume = make_label();
            cold &c = later([this, &resume] {
                a.mov_imm(RAX, reinterpret_cast<u64>(PPC::store_wake_mask));
                a.alui(CMP, false, at(RAX, 0), 0);
                a.jcc(CC_E, resume);
                a.mov_imm(RCX, reinterpret_cast<u64>(PPC::store_wake_ctx));
                call_keeping(c_entry<STORE_WAKE>(PPC::store_wake));
                a.jmp(resume);
            });
            a.test(false, stored, stored);
            // `stored` lives in a register no key owns: kept through memory over the call.
            a.store8(at(RS, L.rs_spill + 8 * (QUAD_SLOT + 2)), stored);
            a.jcc(CC_NE, c.from);
            a.bind(resume);
            a.movzx8(stored, at(RS, L.rs_spill + 8 * (QUAD_SLOT + 2)));
        }
        a.store_imm8(at(CPU, L.reserved), 0);
        a.mov(false, RAX, at(CPU, L.xer));
        a.shi(SHR, false, RAX, 31);
        a.lea(false, RAX, at(RAX, stored, 1, 0));
        a.store8(crf_at(0), RAX);
        s.cr[0] = {};
        return result::done;
    }
