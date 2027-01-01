struct front {
    const layout &L;
    const bool sf, free, guarded, dry;
    MIR_context_t ctx{};
    MIR_item_t f{};
    MIR_func_t fn{};
    MIR_reg_t cpu{}, win{}, rs{}, bud{}, ap{};
    MIR_reg_t g[32]{};
    // Prototypes for calls into C: protos[n] takes n 64-bit integers and returns one.
    MIR_item_t protos[5]{};
    u32 dirty{}, written{}, head_dirty{};
    // A trace with no loop (lazy): each GPR loaded where an instruction first names it (load_named),
    // not at the entry; loaded, those so far (a write counts).
    bool lazy{};
    u32 loaded{};
    // The FPRs as double variables (where the trace has FP: fp_vars), dirty and written as the GPRs;
    // uses_fp once an FP instruction is emitted (the block's guard then G_FP: page).
    MIR_reg_t fr[32]{};
    u32 fdirty{}, fwritten{};
    bool fp_vars{}, uses_fp{};
    // The VRs (VMX128's 128) as V128 variables, each made at its first use and loaded at the entry
    // (inserted before the head: entry_at), dirty and written as the GPRs; uses_vec once a VMX
    // instruction is emitted (the guard then G_VEC or G_FP_VEC). A VR lies as the direct tier keeps
    // it: its four words element 0 first, each word host-endian (a quadword load rev32'd).
    MIR_reg_t vrv[128]{};
    u64 vdirty[2]{}, vwritten[2]{};
    // The device access being emitted's specialization (io_spec, free running).
    io_spec cur_spec{};
    bool uses_vec{};
    MIR_insn_t entry_at{};
    guard page = G_EVENT;
    u32 temps{};
    // The trace being compiled, as compile_pass keeps it.
    u32 seg{};
    bool has_follow{}, loop_back{}, went_round{};
    // The trace only waits: each round loads and compares, and nothing it keeps changes (waits_only).
    bool waits{};
    u64 follow_ea{}, trace_start{};
    MIR_label_t head{};
    // The charges, known from the dry pass: each segment's instruction count.
    std::vector<u32> counts;
    std::vector<planned_site> sites;
    // The last compare made into each CR field on this path (a bc on it branches on its operands).
    struct compared {
        bool valid{}, sign{};
        MIR_op_t x{}, y{};
    } cmp[8];
    u64 cia{};
    // Why the compile ended where it did (the census's ends-before).
    u32 ended_at{};
    // Hard links (rule 6, as the direct tier's, the SH4 MIR tier's way): a static exit from the
    // first segment to a block in its page loads its link word, which the engine fills with the
    // target's native entry (jit::link); until then, 0, the exit goes through the dispatch.
    bool link_ok{};
    u64 *link_words{};
    u32 link_cap{}, first_physical{};
    std::vector<native_block::link> links;

    front(const layout &l, bool mode64, bool free_layout, bool guard, bool dry_pass)
        : L(l), sf(mode64), free(free_layout), guarded(guard), dry(dry_pass) {}

    // ---- MIR building ----
    MIR_op_t R(MIR_reg_t r) { return MIR_new_reg_op(ctx, r); }
    MIR_op_t K(i64 v) { return MIR_new_int_op(ctx, v); }
    MIR_op_t KU(u64 v) { return MIR_new_uint_op(ctx, v); }
    // (The core's by its own offsets: its register is CPU_PAST past it.)
    MIR_op_t M(MIR_type_t t, i64 disp, MIR_reg_t base) { return MIR_new_mem_op(ctx, t, base == cpu ? disp - CPU_PAST : disp, base, 0, 1); }
    MIR_op_t core_itself() { return CPU_PAST ? R(op3(MIR_ADD, R(cpu), K(-CPU_PAST))) : R(cpu); }
    MIR_reg_t T() {
        char name[16];
        std::snprintf(name, sizeof name, "t%u", temps++);
        return MIR_new_func_reg(ctx, fn, MIR_T_I64, name);
    }
    MIR_reg_t DT() {
        char name[16];
        std::snprintf(name, sizeof name, "d%u", temps++);
        return MIR_new_func_reg(ctx, fn, MIR_T_D, name);
    }
    MIR_reg_t dop2(MIR_insn_code_t c, MIR_op_t b) {
        const MIR_reg_t t = DT();
        I2(c, R(t), b);
        return t;
    }
    MIR_reg_t dop3(MIR_insn_code_t c, MIR_op_t b, MIR_op_t d) {
        const MIR_reg_t t = DT();
        I3(c, R(t), b, d);
        return t;
    }
    // A double constant from its bits (mov + fmov): MIR keeps a double immediate as a data item in
    // the module, which goes when the module is removed (the code is our copy; it would read it).
    MIR_op_t KD(double v) { return R(dop2(MIR_I2DB, KU(std::bit_cast<u64>(v)))); }
    MIR_reg_t op2f(MIR_insn_code_t c, MIR_op_t b) {
        char name[16];
        std::snprintf(name, sizeof name, "s%u", temps++);
        const MIR_reg_t t = MIR_new_func_reg(ctx, fn, MIR_T_F, name);
        I2(c, R(t), b);
        return t;
    }
    void fwr(u32 r, MIR_op_t v) {
        I2(MIR_DMOV, R(fr[r]), v);
        fdirty |= 1u << r;
        fwritten |= 1u << r;
    }
    MIR_reg_t VT() {
        char name[16];
        std::snprintf(name, sizeof name, "q%u", temps++);
        return MIR_new_func_reg(ctx, fn, MIR_T_V128, name);
    }
    MIR_op_t VM(i64 disp, MIR_reg_t base) { return MIR_new_mem_op(ctx, MIR_T_V128, base == cpu ? disp - CPU_PAST : disp, base, 0, 1); }
    MIR_reg_t vget(u32 k) {
        if (!vrv[k]) {
            char name[8];
            std::snprintf(name, sizeof name, "v%u", k);
            vrv[k] = MIR_new_func_reg(ctx, fn, MIR_T_V128, name);
            MIR_insn_t load = MIR_new_insn(ctx, MIR_VMOV, R(vrv[k]), VM(L.vr + 16 * k, cpu));
            if (entry_at) MIR_insert_insn_before(ctx, f, entry_at, load);
            else put(load);
        }
        return vrv[k];
    }
    void vset(u32 k, MIR_reg_t v) {
        I2(MIR_VMOV, R(vget(k)), R(v));
        vdirty[k / 64] |= 1ull << (k % 64);
        vwritten[k / 64] |= 1ull << (k % 64);
    }
    // Raw NEON (the MIR fork's VRAW ops): the instruction as a64.h encodes it with its registers 0.
    template<class F> static u32 enc(F &&fn_) {
        a64::buffer b;
        fn_(b);
        return b.w.back();
    }
    MIR_reg_t vraw(MIR_insn_code_t c, u32 e, std::initializer_list<MIR_op_t> in, bool to_int = false) {
        const MIR_reg_t d = to_int ? T() : VT();
        std::vector<MIR_op_t> ops{R(d)};
        ops.insert(ops.end(), in.begin(), in.end());
        ops.push_back(KU(e));
        put(MIR_new_insn_arr(ctx, c, ops.size(), ops.data()));
        return d;
    }
    MIR_reg_t v0(u32 e) { return vraw(MIR_VRAW0, e, {}); }
    MIR_reg_t v1(u32 e, MIR_reg_t n) { return vraw(MIR_VRAW1, e, {R(n)}); }
    MIR_reg_t v2(u32 e, MIR_reg_t n, MIR_reg_t m) { return vraw(MIR_VRAW2, e, {R(n), R(m)}); }
    MIR_reg_t v1t(u32 e, MIR_reg_t d, MIR_reg_t n) { return vraw(MIR_VRAW1T, e, {R(d), R(n)}); }
    MIR_reg_t v2t(u32 e, MIR_reg_t d, MIR_reg_t n, MIR_reg_t m) { return vraw(MIR_VRAW2T, e, {R(d), R(n), R(m)}); }
    MIR_reg_t vtoi(u32 e, MIR_reg_t n) { return vraw(MIR_VRAWTOI, e, {R(n)}, true); }
    MIR_reg_t vfromi(u32 e, MIR_op_t x) { return vraw(MIR_VRAWFROMI, e, {x}); }
    MIR_reg_t vfromit(u32 e, MIR_reg_t d, MIR_op_t x) { return vraw(MIR_VRAWFROMIT, e, {R(d), x}); }
    // A 128-bit constant: its low and high doublewords.
    MIR_reg_t vconst(u64 lo, u64 hi) {
        const MIR_reg_t v = vfromi(enc([](a64::buffer &b) { b.fmov_d_x(0, 0); }), R(op2(MIR_MOV, KU(lo))));
        return vfromit(enc([](a64::buffer &b) { b.ins_d1(0, 0); }), v, R(op2(MIR_MOV, KU(hi))));
    }
    MIR_reg_t vdup32(MIR_op_t x) { return vfromi(enc([](a64::buffer &b) { b.dup_4s_w(0, 0); }), x); }
    MIR_reg_t vdup8(MIR_op_t x) { return vfromi(enc([](a64::buffer &b) { b.dup_16b_w(0, 0); }), x); }
    MIR_reg_t vdup16(MIR_op_t x) { return vfromi(enc([](a64::buffer &b) { b.dup_8h_w(0, 0); }), x); }
    void put(MIR_insn_t i) { MIR_append_insn(ctx, f, i); }
    void I2(MIR_insn_code_t c, MIR_op_t a, MIR_op_t b) { put(MIR_new_insn(ctx, c, a, b)); }
    void I3(MIR_insn_code_t c, MIR_op_t a, MIR_op_t b, MIR_op_t d) { put(MIR_new_insn(ctx, c, a, b, d)); }
    MIR_reg_t op2(MIR_insn_code_t c, MIR_op_t b) {
        const MIR_reg_t t = T();
        I2(c, R(t), b);
        return t;
    }
    MIR_reg_t op3(MIR_insn_code_t c, MIR_op_t b, MIR_op_t d) {
        const MIR_reg_t t = T();
        I3(c, R(t), b, d);
        return t;
    }
    MIR_reg_t notv(MIR_op_t x) { return op3(MIR_XOR, x, K(-1)); }
    MIR_reg_t ld(MIR_type_t t, i64 disp, MIR_reg_t base) { return op2(MIR_MOV, M(t, disp, base)); }
    void st(MIR_type_t t, i64 disp, MIR_reg_t base, MIR_op_t v) { I2(MIR_MOV, M(t, disp, base), v); }
    // A call into C (AAPCS: x19-x28 kept, so the pinned registers are), its result. On the fixed
    // clock the budget to the run state over it and back (x15 is caller-saved; a helper may charge
    // it). The guest registers stay in their variables (MIR keeps them across the call, in
    // callee-saved registers or its frame); a helper that reads or writes them is given them in
    // memory by the caller (write_back) and its results read back.
    MIR_reg_t call(const void *fn_address, std::initializer_list<MIR_op_t> args) {
        const MIR_reg_t res = T();
        const MIR_reg_t addr = op2(MIR_MOV, KU(reinterpret_cast<u64>(fn_address)));
        if (!free) st(MIR_T_I64, L.rs_budget, rs, R(bud));
        std::vector<MIR_op_t> ops{MIR_new_ref_op(ctx, protos[args.size()]), R(addr), R(res)};
        ops.insert(ops.end(), args.begin(), args.end());
        put(MIR_new_insn_arr(ctx, MIR_CALL, ops.size(), ops.data()));
        if (!free) I2(MIR_MOV, R(bud), M(MIR_T_I64, L.rs_budget, rs));
        return res;
    }
    MIR_label_t label() { return MIR_new_label(ctx); }
    void bind(MIR_label_t l) { put(l); }
    void jmp(MIR_label_t l) { put(MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, l))); }
    void br3(MIR_insn_code_t c, MIR_label_t l, MIR_op_t a, MIR_op_t b) { put(MIR_new_insn(ctx, c, MIR_new_label_op(ctx, l), a, b)); }
    void br2(MIR_insn_code_t c, MIR_label_t l, MIR_op_t a) { put(MIR_new_insn(ctx, c, MIR_new_label_op(ctx, l), a)); }

    // ---- Guest state ----
    MIR_reg_t rd_(u32 r) { return g[r]; }
    void wr(u32 r, MIR_op_t v) {
        I2(MIR_MOV, R(g[r]), v);
        dirty |= 1u << r;
        written |= 1u << r;
        loaded |= 1u << r;
    }
    // Before an instruction of a trace with no loop: the GPRs its rS/rD, rA and rB fields name, loaded
    // where not yet, by the form (named_gprs; more than it reads at times: a destination, an X-form
    // FPR's number; MIR drops a load nothing reads). Loaded at the entry, every live one held a
    // register from there to its first use, and MIR spilled them to its frame (it cannot reload
    // from the CPU). No instruction here reads a GPR outside those fields (lmw, stmw and the string
    // forms end a trace before them), and a call that changes one in memory is followed by its read
    // (emit_io).
    static u32 named_gprs(u32 w) {
        const u32 p = w >> 26, S = 1u << ((w >> 21) & 31), A = 1u << ((w >> 16) & 31), B = 1u << ((w >> 11) & 31);
        switch (p) {
        case 16: case 17: case 18: case 19: case 59: case 63: return 0; // branches, sc, the CR's, FP arithmetic
        case 48: case 49: case 50: case 51: case 52: case 53: case 54: case 55: return A; // FP loads, stores
        case 2: case 3: case 10: case 11: return A;                       // tdi, twi, cmpli, cmpi
        case 20: case 21: return S | A;                                   // rlwimi, rlwinm: rB's place the shift
        case 30: return ((w >> 1) & 0xf) >= 8 ? S | A | B : S | A;        // rldcl/rldcr by rB; the MD forms by sh
        case 4: case 23: case 31: return S | A | B;
        default: return p >= 7 ? S | A : S | A | B;                       // D and DS forms: rB's place the immediate
        }
    }
    void load_named(u32 word) {
        if (!lazy) return;
        for (u32 want = named_gprs(word) & ~loaded; want; want &= want - 1) {
            const u32 r = static_cast<u32>(std::countr_zero(want));
            I2(MIR_MOV, R(g[r]), M(MIR_T_I64, L.gpr + 8 * r, cpu));
            loaded |= 1u << r;
        }
    }
    MIR_op_t mode_word(MIR_reg_t v) { return sf ? R(v) : R(op2(MIR_EXT32, R(v))); }
    MIR_reg_t zext32(MIR_op_t v) { return op2(MIR_UEXT32, v); }
    MIR_reg_t sext32(MIR_op_t v) { return op2(MIR_EXT32, v); }

    void write_back() {
        for (u32 r = 0; r < 32; ++r)
            if (dirty >> r & 1) st(MIR_T_I64, L.gpr + 8 * r, cpu, R(g[r]));
        for (u32 r = 0; r < 32; ++r)
            if (fdirty >> r & 1) I2(MIR_DMOV, M(MIR_T_D, L.fpr + 8 * r, cpu), R(fr[r]));
        for (u32 k = 0; k < 128; ++k)
            if (vdirty[k / 64] >> (k % 64) & 1) I2(MIR_VMOV, VM(L.vr + 16 * k, cpu), R(vrv[k]));
    }
    // Out to the run loop at the `ret` stub (x30 the loop's): the budget back to the run state first.
    void leave() {
        if (!free) st(MIR_T_I64, L.rs_budget, rs, R(bud));
        const MIR_reg_t stub = op2(MIR_MOV, KU(reinterpret_cast<u64>(ret_stub())));
        put(MIR_new_insn(ctx, MIR_JRET, R(stub)));
    }
    // Out mid-segment: its charge back for the instruction at `index` and all after it (exact).
    void refund(u32 index) {
        if (seg >= counts.size() || counts[seg] <= index) return;
        if (!free) I3(MIR_ADD, R(bud), R(bud), K(counts[seg] - index));
        else if (block_count) st(MIR_T_I64, L.rs_count, rs, R(op3(MIR_ADD, R(ld(MIR_T_I64, L.rs_count, rs)), K(counts[seg] - index))));
    }
    void leave_with(u8 exit, u64 pc) {
        st(MIR_T_I64, L.pc, cpu, KU(pc));
        st(MIR_T_U8, L.rs_exit, rs, K(exit));
        leave();
    }
    // The CI's dispatch: the aperture's slot for the pc (its low word), P's [P-16] into x21 and its
    // [P-8] the code to go on at.
    // The aperture is x23's (pinned, as for the direct tier).
    void dispatch_tail(MIR_op_t low_word) {
        if (!free) st(MIR_T_I64, L.rs_budget, rs, R(bud));
        const MIR_reg_t lw = op2(MIR_MOV, low_word);
        const MIR_reg_t p = op2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, 0, ap, lw, 2));
        I2(MIR_MOV, R(win), M(MIR_T_I64, -16, p));
        const MIR_reg_t code = ld(MIR_T_I64, -8, p);
        put(MIR_new_insn(ctx, MIR_JRET, R(code)));
    }
    void dispatch(u64 target) {
        st(MIR_T_I64, L.pc, cpu, KU(target));
        // Linked: on into the target's native entry, the budget live in x15 and x21 the window it
        // shares (a target in the first segment's page runs in this context).
        if (link_ok && seg == 0 && (target >> 12) == (trace_start >> 12) && links.size() < link_cap) {
            const u32 k = static_cast<u32>(links.size());
            links.push_back({k, target, (first_physical & ~0xfffu) | static_cast<u32>(target & 0xfff)});
            const MIR_reg_t word = op2(MIR_MOV, KU(reinterpret_cast<u64>(link_words + k)));
            const MIR_reg_t to = ld(MIR_T_I64, 0, word);
            const MIR_label_t unlinked = label();
            br3(MIR_BEQ, unlinked, R(to), K(0));
            put(MIR_new_insn(ctx, MIR_JRET, R(to)));
            bind(unlinked);
        }
        dispatch_tail(KU(target & 0xffffffffull));
    }
    // To a pc in a register; above 4 GB (64-bit mode), out to the loop (exit_pc64).
    void dispatch_reg(MIR_reg_t pc, bool check64) {
        st(MIR_T_I64, L.pc, cpu, R(pc));
        if (check64) {
            const MIR_label_t ok = label();
            const MIR_reg_t hi = op3(MIR_URSH, R(pc), K(32));
            br3(MIR_BEQ, ok, R(hi), K(0));
            st(MIR_T_U8, L.rs_exit, rs, K(L.exit_pc64));
            leave();
            bind(ok);
        }
        dispatch_tail(R(zext32(R(pc))));
    }

    // ---- The condition register ----
    // A field from a compare of x with y: LT GT EQ, then XER[SO].
    void set_field(u32 field, MIR_op_t x, MIR_op_t y, bool sign) {
        // Copies: a guest register named here may be written before the bc that branches on them.
        if (x.mode == MIR_OP_REG) x = R(op2(MIR_MOV, x));
        if (y.mode == MIR_OP_REG) y = R(op2(MIR_MOV, y));
        const MIR_reg_t lt = op3(sign ? MIR_LT : MIR_ULT, x, y);
        const MIR_reg_t gt = op3(sign ? MIR_GT : MIR_UGT, x, y);
        const MIR_reg_t eq = op3(MIR_EQ, x, y);
        const MIR_reg_t so = op3(MIR_URSH, R(ld(MIR_T_U32, L.xer, cpu)), K(31));
        MIR_reg_t v = op3(MIR_LSH, R(lt), K(3));
        v = op3(MIR_OR, R(v), R(op3(MIR_LSH, R(gt), K(2))));
        v = op3(MIR_OR, R(v), R(op3(MIR_LSH, R(eq), K(1))));
        v = op3(MIR_OR, R(v), R(so));
        st(MIR_T_U8, L.crf + field, cpu, R(v));
        cmp[field] = {true, sign, x, y};
    }
    // Rc=1: CR0 from the result, in the mode's width.
    void record(MIR_reg_t v) { set_field(0, mode_word(v), K(0), true); }
    MIR_reg_t cr_bit(u32 bit) {
        const MIR_reg_t b = ld(MIR_T_U8, L.crf + (bit >> 2), cpu);
        return op3(MIR_AND, R(op3(MIR_URSH, R(b), K(3 - (bit & 3)))), K(1));
    }
    void set_cr_bit(u32 bit, MIR_reg_t v) {
        const u32 field = bit >> 2, m = 1u << (3 - (bit & 3));
        const MIR_reg_t b = ld(MIR_T_U8, L.crf + field, cpu);
        const MIR_reg_t kept = op3(MIR_AND, R(b), K(~m & 0xf));
        st(MIR_T_U8, L.crf + field, cpu, R(op3(MIR_OR, R(kept), R(op3(MIR_LSH, R(v), K(3 - (bit & 3)))))));
        cmp[field].valid = false;
    }
    // XER[CA] from a 0/1 value.
    void set_ca(MIR_reg_t bit) {
        const MIR_reg_t x = ld(MIR_T_U32, L.xer, cpu);
        const MIR_reg_t kept = op3(MIR_AND, R(x), K(~(1ll << 29) & 0xffffffffll));
        st(MIR_T_U32, L.xer, cpu, R(op3(MIR_OR, R(kept), R(op3(MIR_LSH, R(bit), K(29))))));
    }
    MIR_reg_t get_ca() { return op3(MIR_AND, R(op3(MIR_URSH, R(ld(MIR_T_U32, L.xer, cpu)), K(29))), K(1)); }

    // a + b + carry_in, the carry out of the mode's width (add3).
    MIR_reg_t add3(MIR_op_t a, MIR_op_t b, MIR_op_t cin, MIR_reg_t *carry) {
        const MIR_reg_t ab = op3(MIR_ADD, a, b);
        const MIR_reg_t r = op3(MIR_ADD, R(ab), cin);
        if (carry) {
            if (sf) {
                // Carry out of 64 bits: a+b wrapped, or (a+b)+cin wrapped.
                const MIR_reg_t c1 = op3(MIR_ULT, R(ab), a);
                const MIR_reg_t c2 = op3(MIR_ULT, R(r), R(ab));
                *carry = op3(MIR_OR, R(c1), R(c2));
            } else {
                const MIR_reg_t low = op3(MIR_ADD, R(op3(MIR_ADD, R(zext32(a)), R(zext32(b)))), cin);
                *carry = op3(MIR_AND, R(op3(MIR_URSH, R(low), K(32))), K(1));
            }
        }
        return r;
    }
    // x rotated left by n (0-63, a constant or a register's low six bits).
    MIR_reg_t rotl64(MIR_reg_t x, MIR_op_t n) {
        if (n.mode == MIR_OP_INT) {
            const i64 k = n.u.i & 63;
            if (!k) return op2(MIR_MOV, R(x));
            return op3(MIR_OR, R(op3(MIR_LSH, R(x), K(k))), R(op3(MIR_URSH, R(x), K(64 - k))));
        }
        const MIR_reg_t s = op3(MIR_AND, n, K(63));
        const MIR_reg_t back = op3(MIR_AND, R(op2(MIR_NEG, R(s))), K(63));
        return op3(MIR_OR, R(op3(MIR_LSH, R(x), R(s))), R(op3(MIR_URSH, R(x), R(back))));
    }
    // x rotated left by a constant sh within a width (32: the low word's rotate; 64), masked by m (at
    // most the width's bits): a shift and the mask where m takes bits from one side of the rotate only
    // (the other side's bits never reach m), else both shifts. The direct tier's ror and and in two or
    // three of MIR's, not the doubled word's seven.
    MIR_reg_t rot_masked(MIR_reg_t x, u32 sh, u32 width, u64 m) {
        const u64 low = sh ? (1ull << sh) - 1 : 0; // the bits the rotate brings round from the top
        if (!sh) return op3(MIR_AND, R(x), KU(m));
        if (!(m & low)) return op3(MIR_AND, R(op3(MIR_LSH, R(x), K(sh))), KU(m));
        if (!(m & ~low)) return op3(MIR_AND, R(op3(MIR_URSH, R(x), K(width - sh))), KU(m));
        const MIR_reg_t top = width == 32 ? zext32(R(x)) : x;
        return op3(MIR_AND, R(op3(MIR_OR, R(op3(MIR_LSH, R(x), K(sh))), R(op3(MIR_URSH, R(top), K(width - sh))))), KU(m));
    }
    // The 32-bit rotates: the low word doubled, rotated.
    MIR_reg_t rotl32(MIR_reg_t x, MIR_op_t n) {
        const MIR_reg_t low = zext32(R(x));
        const MIR_reg_t d = op3(MIR_OR, R(low), R(op3(MIR_LSH, R(low), K(32))));
        if (n.mode == MIR_OP_INT) return rotl64(d, K(n.u.i & 31));
        return rotl64(d, R(op3(MIR_AND, n, K(31))));
    }

    // ---- Fault sites ----
    // Before an access: every store to the machine's state done (MIR's DSE and GVN stop here), and
    // the recipe naming each dirty guest register; the access carries the same id. Everything the
    // access needs (its address, a store's value) is made before the recipe, and after the access
    // keep_alive names the same registers again: they stay where the recipe found them through the
    // access (else MIR may give their registers to the address or the value where they are not
    // read again, and a fault there writes those back). The two must agree (compile_trace_mir).
    static constexpr u64 AFTER = 1ull << 32;
    void keep_alive(u32 id) {
        std::vector<MIR_op_t> ops{KU(MIR_USE_CODE_MARKER), KU(id + AFTER)};
        for (const u32 r : sites[id].order) ops.push_back(R(key_var(r)));
        put(MIR_new_insn_arr(ctx, MIR_USE, ops.size(), ops.data()));
    }
    // A site's key: a GPR (0-31) or an FPR (FKEY + r, the site's vkey numbering).
    static constexpr u32 FKEY = 128, VKEY = 256; // VKEY + k: VR k (the site's vkey k)
    MIR_reg_t key_var(u32 k) const { return k >= VKEY ? vrv[k - VKEY] : k >= FKEY ? fr[k - FKEY] : g[k]; }
    u32 site(u32 instruction) {
        const u32 id = static_cast<u32>(sites.size());
        planned_site s{static_cast<u16>(instruction), static_cast<u16>(seg), dirty, {}};
        std::vector<MIR_op_t> ops{KU(MIR_USE_ASYNC_MEMORY)};
        put(MIR_new_insn_arr(ctx, MIR_USE, ops.size(), ops.data()));
        ops = {KU(MIR_USE_CODE_MARKER), KU(id)};
        for (u32 r = 0; r < 32; ++r)
            if (dirty >> r & 1) ops.push_back(R(g[r])), s.order.push_back(r);
        for (u32 r = 0; r < 32; ++r)
            if (fdirty >> r & 1) ops.push_back(R(fr[r])), s.order.push_back(FKEY + r);
        for (u32 k = 0; k < 128; ++k)
            if (vdirty[k / 64] >> (k % 64) & 1) ops.push_back(R(vrv[k])), s.order.push_back(VKEY + k);
        put(MIR_new_insn_arr(ctx, MIR_USE, ops.size(), ops.data()));
        sites.push_back(std::move(s));
        return id;
    }
    MIR_op_t marked(MIR_op_t m, u32 id) {
        m.u.mem.code_marker = id + 1;
        return m;
    }

    enum class result { done, end_before, end_after, follow };
    result emit(u32 op, u32 index);
    result emit_access(u32 op, const access_desc &k, u32 index);
    result emit_io(u32 op, u32 index);
    result emit_reservation(u32 op, std::string_view name, u32 index);
    result emit_fp(u32 op, std::string_view name, u32 index);
    result emit_vmx(u32 op, std::string_view name, u32 index);
    // Rc=1 on an FP instruction: CR1 from FPSCR[FX FEX VX OX].
    void fp_record(u32 op) {
        if (!(op & 1)) return;
        st(MIR_T_U8, L.crf + 1, cpu, R(op3(MIR_URSH, R(ld(MIR_T_U32, L.fpscr, cpu)), K(28))));
        cmp[1].valid = false;
    }
    // An address's window offset: 32-bit mode, the low word; 64-bit mode, the address below 4 GB,
    // above it the window's never-mapped upper half (its start: the access faults as one above 4 GB).
    MIR_reg_t window_offset(MIR_reg_t ea) {
        if (!sf) return zext32(R(ea));
        const MIR_reg_t nz = op3(MIR_NE, R(op3(MIR_URSH, R(ea), K(32))), K(0));
        const MIR_reg_t keep = op3(MIR_AND, R(ea), R(op3(MIR_SUB, R(nz), K(1))));
        return op3(MIR_OR, R(keep), R(op3(MIR_LSH, R(nz), K(32))));
    }
    result emit_branch(u32 op, std::string_view name);
    void back_edge();
    void hand_over(u64 at);
};
