    // ---- Registers ----
    u16 gpr_pool() const {
        const u16 base = 1u << RSI | 1u << RDI | 1u << RBP | 1u << R8 | 1u << R9 | 1u << R10 | 1u << R11;
        return free ? base | 1u << RBX : base; // (free running keeps no budget)
    }
    static constexpr u16 xmm_pool() { return 0xfff0; }
    void touch(u32 key) {
        stamps[key] = ++stamp;
        if (!final && w.last[key] != now + 1) w.last[key] = now + 1, w.met.emplace_back(key, now);
    }
    // How far off a key's next use is.
    u32 next_use(u32 key) const {
        if (!have_uses) return ~0u - stamps[key];
        // (From where the last look ended: the instructions are gone through in order but for the slow paths'.)
        const u32 first = w.from[key], end = w.from[key + 1];
        u32 i = w.look[key];
        while (i > first && w.at[i - 1] > now) --i;
        while (i < end && w.at[i] <= now) ++i;
        w.look[key] = i;
        if (i < end) return w.at[i];
        return went_back && first < end ? length + w.at[first] : ~0u;
    }
    // The first pass's uses by key.
    void sort_uses() {
        w.from.fill(0);
        for (const auto &[key, at] : w.met) ++w.from[key + 1];
        for (u32 k = 0; k < KEYS + VKEYS; ++k) w.from[k + 1] += w.from[k];
        std::copy_n(w.from.begin(), KEYS + VKEYS, w.look.begin());
        w.at.resize(w.met.size());
        for (const auto &[key, at] : w.met) w.at[w.look[key]++] = at;
        std::copy_n(w.from.begin(), KEYS + VKEYS, w.look.begin());
        have_uses = true;
    }
    u32 use_count(u32 key) const { return w.from[key + 1] - w.from[key]; }
    bool used_later(u32 key) const { return !have_uses || next_use(key) != ~0u; }

    mem gpr_at(u32 k) const { return at(CPU, k == LR ? L.lr : k == CTR ? L.ctr : L.gpr + 8 * k); }
    mem v_at(u32 k) const { return at(CPU, k >= FPR ? L.fpr + 8 * (k - FPR) : L.vr + 16 * k); }
    mem crf_at(u32 f) const { return at(CPU, L.crf + f); }
    mem slot(u32 i) const { return at(RS, L.rs_spill + 8 * i); }

    // A key's register to memory. (CA's, into XER, spends the register and the flags.)
    void store_key(u32 k, u8 r) {
        if (k != CA) return a.store(true, gpr_at(k), r);
        a.shi(SHL, false, r, 29);
        a.alui(AND, false, at(CPU, L.xer), static_cast<i32>(~(1u << 29)));
        a.alu_mem(OR, false, at(CPU, L.xer), r);
    }
    void store_known(u32 k, u64 v) {
        if (k == CA) {
            if (v) a.alui(OR, false, at(CPU, L.xer), 1 << 29);
            else a.alui(AND, false, at(CPU, L.xer), static_cast<i32>(~(1u << 29)));
        } else if (fits32(static_cast<i64>(v))) a.store_imm(true, gpr_at(k), static_cast<i32>(v));
        else a.mov_imm_flags(RAX, v), a.store(true, gpr_at(k), RAX);
    }
    void load_key(u32 k, u8 r) {
        if (k != CA) return a.mov(true, r, gpr_at(k));
        a.mov(false, r, at(CPU, L.xer));
        a.shi(SHR, false, r, 29);
        a.alui(AND, false, r, 1);
    }
    void bind_key(u32 k, u8 r) { s.host[k] = r, s.key_of[r] = static_cast<u8>(k); }
    void unbind_key(u32 k) {
        if (s.host[k] == NOREG) return;
        s.key_of[s.host[k]] = NOREG;
        s.host[k] = NOREG;
    }
    void evict(u8 r) {
        const u32 k = s.key_of[r];
        if (s.dirty & bit(k) && !(s.known & bit(k))) store_key(k, r), s.dirty &= ~bit(k);
        unbind_key(k);
    }
    // A register held for this instruction only.
    u8 alloc() {
        static constexpr u8 order[] = {RSI, RDI, RBX, RBP, R8, R9, R10, R11};
        const u16 pool = gpr_pool() & ~locked;
        u8 best = NOREG;
        u64 far = 0;
        for (u8 r : order) {
            if (!(pool >> r & 1)) continue;
            const u8 k = s.key_of[r];
            if (k == NOREG) {
                best = r;
                break;
            }
            const u64 d = 2ull * next_use(k) + (s.dirty & bit(k) && !(s.known & bit(k)) ? 0 : 1);
            if (best == NOREG || d > far) best = r, far = d;
        }
        if (s.key_of[best] != NOREG) evict(best);
        locked |= 1u << best;
        return best;
    }
    // The register holding a key's value.
    u8 use(u32 k) {
        touch(k);
        u8 h = s.host[k];
        if (h == NOREG) {
            h = alloc();
            if (s.known & bit(k)) a.mov_imm_flags(h, s.value[k]);
            else load_key(k, h);
            bind_key(k, h);
        }
        locked |= 1u << h;
        return h;
    }
    // The same, or the key's memory where nothing after this reads it.
    opnd rm(u32 k) {
        if (s.host[k] == NOREG && !(s.known & bit(k)) && !used_later(k)) return touch(k), opnd(gpr_at(k));
        return use(k);
    }
    // A key's register, the key about to be written from it: its old value stays there until commit().
    u8 pick(u32 k) {
        touch(k);
        before_write(k);
        u8 h = s.host[k];
        if (h == NOREG) h = alloc();
        locked |= 1u << h;
        return h;
    }
    void commit(u32 k, u8 h, bool upper_zero = false) {
        if (s.host[k] != h) unbind_key(k), bind_key(k, h);
        s.dirty |= bit(k);
        s.known &= ~bit(k);
        set_upper(k, upper_zero);
    }
    void set_upper(u32 k, bool zero) { s.upper_zero = zero ? s.upper_zero | bit(k) : s.upper_zero & ~bit(k); }
    // A register to write a key's new value to (sources used before this keep theirs until it is written).
    u8 def(u32 k, bool upper_zero = false) {
        const u8 h = pick(k);
        commit(k, h, upper_zero);
        return h;
    }
    void set_known(u32 k, u64 v) {
        touch(k);
        before_write(k);
        unbind_key(k);
        s.known |= bit(k), s.dirty |= bit(k);
        s.value[k] = v;
        set_upper(k, !(v >> 32));
    }
    bool is_known(u32 k) const { return s.known & bit(k); }
    bool upper(u32 k) const { return s.upper_zero & bit(k); }
    void copy(u32 to, u32 from) {
        if (to == from) return;
        if (is_known(from)) return touch(from), set_known(to, s.value[from]);
        const bool zero = upper(from);
        const u8 x = use(from), d = def(to, zero);
        a.mov(true, d, x);
    }

    // Before a key is written: a compare holding it keeps the old value in a scratch word. (Neither the flags nor a
    // general scratch register changes: xmm3 is this function's alone.)
    void before_write(u32 k) {
        const auto holds = [&](const ref &r) { return r.kind == ref::KEY && r.n == k; };
        bool any = false;
        for (const field &c : s.cr) any = any || ((c.kind == field::CMP || c.kind == field::FCMP) && (holds(c.a) || holds(c.b)));
        if (!any) return;
        ref to;
        if (k < KEYS && is_known(k)) to = {ref::CONST, 0, s.value[k]};
        else {
            u32 taken = 0;
            for (const field &c : s.cr) {
                if (c.a.kind == ref::SLOT) taken |= 1u << c.a.n;
                if (c.b.kind == ref::SLOT) taken |= 1u << c.b.n;
            }
            to = {ref::SLOT, static_cast<u8>(std::countr_one(taken)), 0};
            if (k >= FPR) {
                u8 x = s.vhost[k];
                if (x == NOREG) x = 3, a.vload64(3, v_at(k));
                a.vstore64(slot(to.n), x);
            } else if (s.host[k] != NOREG) a.store(true, slot(to.n), s.host[k]);
            else a.vload64(3, gpr_at(k)), a.vstore64(slot(to.n), 3);
        }
        for (field &c : s.cr) {
            if (holds(c.a)) c.a = to;
            if (holds(c.b)) c.b = to;
        }
    }

    // ---- Vector registers ----
    void vstore_key(u32 k, u8 x) {
        if (k >= FPR) a.vstore64(v_at(k), x);
        else a.vstore(v_at(k), x);
    }
    void vload_key(u32 k, u8 x) {
        if (k >= FPR) a.vload64(x, v_at(k));
        else a.vload(x, v_at(k));
    }
    void vbind(u32 k, u8 x) { s.vhost[k] = x, s.vkey_of[x] = static_cast<u8>(k); }
    void vunbind(u32 k) {
        if (s.vhost[k] == NOREG) return;
        s.vkey_of[s.vhost[k]] = NOREG;
        s.vhost[k] = NOREG;
    }
    u8 valloc() {
        u8 best = NOREG;
        u64 far = 0;
        for (u8 x = 4; x < 16; ++x) {
            if (vlocked >> x & 1) continue;
            const u8 k = s.vkey_of[x];
            if (k == NOREG) {
                best = x;
                break;
            }
            const u64 d = 2ull * next_use(KEYS + k) + (s.vis_dirty(k) ? 0 : 1);
            if (best == NOREG || d > far) best = x, far = d;
        }
        if (const u8 k = s.vkey_of[best]; k != NOREG) {
            if (s.vis_dirty(k)) vstore_key(k, best), s.vset_dirty(k, false);
            vunbind(k);
        }
        vlocked |= 1u << best;
        return best;
    }
    u8 vuse(u32 k) {
        touch(KEYS + k);
        u8 x = s.vhost[k];
        if (x == NOREG) x = valloc(), vload_key(k, x), vbind(k, x);
        vlocked |= 1u << x;
        return x;
    }
    u8 vpick(u32 k) {
        touch(KEYS + k);
        if (k >= FPR) before_write(k);
        u8 x = s.vhost[k];
        if (x == NOREG) x = valloc();
        vlocked |= 1u << x;
        return x;
    }
    void vcommit(u32 k, u8 x) {
        if (s.vhost[k] != x) vunbind(k), vbind(k, x);
        s.vset_dirty(k, true);
    }
    u8 vdef(u32 k) {
        const u8 x = vpick(k);
        vcommit(k, x);
        return x;
    }

    // ---- MXCSR ----
    void scalar_mode() {
        if (s.vmx_mode) a.vldmxcsr(slot(MXCSR_SLOT)), s.vmx_mode = false;
    }
    void vector_mode() {
        if (s.vmx_mode) return;
        if (!s.mxcsr_saved) a.vstmxcsr(slot(MXCSR_SLOT)), s.mxcsr_saved = true;
        a.vldmxcsr(a.k32(VMX_MXCSR));
        s.vmx_mode = true;
    }

    // ---- The condition register ----
    void set_compare(u32 f, ref x, ref y, bool sign, bool word) {
        for (ref *r : {&x, &y})
            if (r->kind == ref::KEY && is_known(r->n)) *r = {ref::CONST, 0, s.value[r->n]};
        if (x.kind == ref::CONST && y.kind == ref::CONST) {
            u64 p = x.v, q = y.v;
            if (word) {
                p = sign ? static_cast<u64>(static_cast<i64>(static_cast<i32>(p))) : static_cast<u32>(p);
                q = sign ? static_cast<u64>(static_cast<i64>(static_cast<i32>(q))) : static_cast<u32>(q);
            }
            const bool lt = sign ? static_cast<i64>(p) < static_cast<i64>(q) : p < q;
            s.cr[f] = {field::VAL, static_cast<u8>(p == q ? 2 : lt ? 8 : 4)};
            return;
        }
        s.cr[f] = {field::CMP, 0, sign, word, x, y};
    }
    static ref key(u32 k) { return {ref::KEY, static_cast<u8>(k), 0}; }
    static ref constant(u64 v) { return {ref::CONST, 0, v}; }
    // Rc=1: CR0 from the result, in the mode's width.
    void record(u32 k) { set_compare(0, key(k), constant(0), true, !sf); }

    // The operands of a field's compare into registers where they are used again.
    void ready(const field &c) {
        if (c.kind == field::FCMP) scalar_mode();
        for (const ref &r : {c.a, c.b}) {
            if (r.kind != ref::KEY) continue;
            if (r.n >= FPR) {
                if (used_later(KEYS + r.n) || s.vhost[r.n] != NOREG) vuse(r.n);
            } else if (used_later(r.n) || s.host[r.n] != NOREG) use(r.n);
        }
    }
    // The flags of a field's integer compare. (rax and rcx scratch.)
    void compare_flags(const field &c) {
        const bool w = !c.word;
        struct operand { bool k; u64 v; opnd o; };
        const auto resolve = [&](const ref &r) -> operand {
            if (r.kind == ref::CONST) return {true, r.v, RAX};
            if (r.kind == ref::SLOT) return {false, 0, slot(r.n)};
            if (is_known(r.n)) return {true, s.value[r.n], RAX};
            if (s.host[r.n] != NOREG) return {false, 0, s.host[r.n]};
            return {false, 0, gpr_at(r.n)};
        };
        operand x = resolve(c.a);
        const operand y = resolve(c.b);
        if (x.k) a.mov_imm(RAX, x.v), x = {false, 0, RAX};
        if (y.k) {
            const i64 v = c.word ? static_cast<i32>(y.v) : static_cast<i64>(y.v);
            if (!v && !x.o.is_mem) a.test(w, x.o.r, x.o.r);
            else if (fits32(v)) a.alui(CMP, w, x.o, static_cast<i32>(v));
            else a.mov_imm(RCX, static_cast<u64>(v)), a.op(0, 0, 0x39, w, RCX, x.o);
        } else if (x.o.is_mem && y.o.is_mem) a.mov(w, RAX, x.o), a.alu(CMP, w, RAX, y.o);
        else if (x.o.is_mem) a.op(0, 0, 0x39, w, y.o.r, x.o);
        else a.alu(CMP, w, x.o.r, y.o);
    }
    // The flags of a field's compare of doubles, as vucomisd a, b sets them (swapped: b, a).
    void compare_doubles(const field &c, bool swapped = false) {
        const auto resolve = [&](const ref &r) -> opnd {
            if (r.kind == ref::SLOT) return slot(r.n);
            return s.vhost[r.n] != NOREG ? opnd(s.vhost[r.n]) : opnd(v_at(r.n));
        };
        opnd x = resolve(swapped ? c.b : c.a);
        const opnd y = resolve(swapped ? c.a : c.b);
        if (x.is_mem) a.vload64(0, x.m), x = opnd(u8{0});
        a.vex(1, 1, 0x2e, false, false, x.r, 0, y);
    }
    // A pending field's byte into eax (rcx scratch).
    void field_byte(const field &c) {
        if (c.kind == field::FCMP) {
            compare_doubles(c);
            a.mov_imm_flags(RAX, 4);
            a.mov_imm_flags(RCX, 8), a.cmov(CC_B, false, RAX, RCX);
            a.mov_imm_flags(RCX, 2), a.cmov(CC_E, false, RAX, RCX);
            a.mov_imm_flags(RCX, 1), a.cmov(CC_P, false, RAX, RCX);
            return;
        }
        if (c.kind == field::VAL) a.mov_imm_flags(RAX, c.val);
        else {
            compare_flags(c);
            a.mov_imm_flags(RAX, 2);
            a.mov_imm_flags(RCX, 4), a.cmov(c.sign ? CC_G : CC_A, false, RAX, RCX);
            a.mov_imm_flags(RCX, 8), a.cmov(c.sign ? CC_L : CC_B, false, RAX, RCX);
        }
        a.mov(false, RCX, at(CPU, L.xer));
        a.shi(SHR, false, RCX, 31);
        a.alu(OR, false, RAX, RCX);
    }
    void store_fpcc() { // from eax
        a.shi(SHL, false, RAX, 12);
        a.mov(false, RCX, at(CPU, L.fpscr));
        a.alui(AND, false, RCX, static_cast<i32>(~0xf000u));
        a.alu(OR, false, RCX, RAX);
        a.store(false, at(CPU, L.fpscr), RCX);
    }
    // Every pending field chosen by `which` (bit f; bit 8 FPCC) into memory.
    void settle(u32 which) {
        for (u32 f = 0; f < 8; ++f) {
            if (!(which >> f & 1) || s.cr[f].kind == field::MEM) continue;
            if (s.cr[f].kind == field::FCMP) scalar_mode();
            field_byte(s.cr[f]);
            a.store8(crf_at(f), RAX);
            if (which >> FPCC & 1 && s.cr[FPCC].kind != field::MEM && s.cr[FPCC] == s.cr[f]) store_fpcc(), s.cr[FPCC] = {};
            s.cr[f] = {};
        }
        if (which >> FPCC & 1 && s.cr[FPCC].kind != field::MEM) scalar_mode(), field_byte(s.cr[FPCC]), store_fpcc(), s.cr[FPCC] = {};
    }
    // Jumps to l where CR bit bi is `want`. (The field's operands readied before; rax, rcx scratch.)
    void jump_bit(u32 bi, bool want, label &l) {
        const field &c = s.cr[bi >> 2];
        const u32 b = bi & 3;
        const auto jump = [&](u8 set) { a.jcc(want ? set : inverse(set), l); };
        if (c.kind == field::MEM) return a.testi8(crf_at(bi >> 2), static_cast<u8>(8 >> b)), jump(CC_NE);
        if (c.kind == field::FCMP) {
            compare_doubles(c, b == 0);
            if (b == 0 || b == 1) return jump(CC_A);
            if (b == 3) return jump(CC_P);
            if (!want) return a.jcc(CC_P, l), a.jcc(CC_NE, l);
            const u32 unordered = a.jcc8(CC_P);
            a.jcc(CC_E, l);
            return a.bind8(unordered);
        }
        if (b == 3) return a.testi(false, at(CPU, L.xer), 0x80000000u), jump(CC_NE);
        if (c.kind == field::VAL) {
            if (((c.val >> (3 - b)) & 1) == want) a.jmp(l);
            return;
        }
        compare_flags(c);
        jump(b == 2 ? CC_E : b == 0 ? (c.sign ? CC_L : CC_B) : (c.sign ? CC_G : CC_A));
    }
