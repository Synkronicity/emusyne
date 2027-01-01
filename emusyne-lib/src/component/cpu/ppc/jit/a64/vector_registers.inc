    // The floating-point instructions (ppc_fpu.cpp's semantics; fp_named: f*, lf*, stf*), under the
    // block's G_FP guard.
    result emit_fp(u32 op, std::string_view name, op_id id, u32 index);
    // The vector unit's loads, stores, bitwise ops and permutes (ppc_vmx.cpp's), under G_VEC: a
    // vector register's four words lie as element 0 first, each word's bytes big-endian, so a
    // quadword is the bytes rev32'd.
    result emit_vmx(u32 op, std::string_view name, op_id id, u32 index);
    // The interpreter's own handler for op, called from native code (its operands and result
    // through the CPU's registers in memory), the host at nearest around it.
    result call_interpreter(u32 op, const op_entry *e);
    // A D3D pack or unpack without an inline form (NORMPACKED32/64): the interpreter's handler by a call where it knows the
    // type and placement (`known`; it stops at the rest, which native code could not see), else the block ends before it.
    // Dead Space 2's NORMPACKED32 loop (8258a1bc-8258a784) left native code ~540,000 times a second for them.
    result d3d_call(u32 op, bool known);
    // The vector registers' base (regs.vr need not be 16-aligned: vr128 is four u32s) into D1, and
    // a register's offset from it, a multiple of 16 that ldr/str q's scaled form takes exactly.
    void vbase() {
        add_const(D1, CPU, L.vr);
        d1_vbase = true;
    }
    static u32 vreg(u32 r) { return 16 * r; }
    // The vector-register cache (the register model's NEON half): v16-v27 hold guest VRs (keys
    // 0-127) and FPRs (keys 128-159) across a block's instructions. An emitter's operand read
    // (vld, fld) is a register move from its host register, loaded once; its result (vst, fst)
    // stays in one, dirty. Dirty ones go to memory at every way out (write_back), before a helper's
    // call (which clobbers v16-v31: the cache is forgotten after it), at a loop's back edge (the
    // loop's head starts with none) and at a trace's conditional branch (CoD2's, below). Never
    // before an access: its site names their homes and the fault handler writes them from the
    // fault context's SIMD registers (note_site).
    static constexpr u32 VFIRST = 16, VCOUNT = 12, VKEYS = 160, FKEY = 128;
    u8 vr_host[VKEYS];
    u8 vh_vr[VCOUNT];
    u32 vh_last[VCOUNT]{};
    u64 vr_dirty[3]{};
    u32 vclock{};
    bool d1_vbase{};
    bool any_vdirty() const { return vr_dirty[0] | vr_dirty[1] | vr_dirty[2]; }
    bool vdirty(u32 k) const { return vr_dirty[k >> 6] >> (k & 63) & 1; }
    // The VRs known to hold no denormal (keys 0-127): what an arithmetic instruction gave, flushed as every result is, and what
    // moves, splats and merges made of those. As operands they need no flush. A property of the value, wherever it is held: every
    // write takes it back (vset_dirty, vst's), and whoever knows better says so after it.
    u64 vr_flat[2]{};
    static bool no_flat() {
        static const bool off = test_env("XBOX360_JIT_VMX_AS_WAS") != nullptr; // (a test's: every flush, and the permutes, as before 2026-12-28)
        return off;
    }
    bool vflat(u32 k) const { return vr_flat[k >> 6] >> (k & 63) & 1; }
    void vset_flat(u32 k, bool on = true) {
        if (on && !no_flat()) vr_flat[k >> 6] |= 1ull << (k & 63);
    }
    // q's denormal lanes made zeros of their sign (v29 scratch), v30 and v31 as flush_constants leaves them: the smallest normal
    // number, and the sign bit. A lane below it in magnitude (a zero, a denormal; not a NaN) loses its low 31 bits.
    void flush_constants() {
        a.movi_4s(30, 0x80, 16);
        a.movi_4s(31, 0x80, 24);
    }
    void flush_lanes(u32 q) {
        a.facgt_4s(29, 30, q);
        a.bic_16b(29, 29, 31);
        a.bic_16b(q, q, 29);
    }
    void vset_dirty(u32 k, bool on) {
        if (on && k < FKEY) vr_flat[k >> 6] &= ~(1ull << (k & 63));
        if (on) vr_dirty[k >> 6] |= 1ull << (k & 63);
        else vr_dirty[k >> 6] &= ~(1ull << (k & 63));
    }
    void vbase_once() {
        if (!d1_vbase) vbase();
    }
    // A key's memory to or from host register h (a VR: 16 bytes from D1, an FPR: 8 from the CPU).
    void vmem(u32 h, u32 k, bool store) {
        if (k >= FKEY) {
            if (store) a.str_d(h, CPU, fpr(k - FKEY));
            else a.ldr_d(h, CPU, fpr(k - FKEY));
        } else {
            vbase_once();
            if (store) a.str_q(h, D1, 16 * k);
            else a.ldr_q(h, D1, 16 * k);
        }
    }
    u32 vhold(u32 k, bool load) {
        if (vr_host[k] != 0xff) {
            vh_last[vr_host[k] - VFIRST] = ++vclock;
            return vr_host[k];
        }
        u32 slot = VCOUNT;
        for (u32 i = 0; i < VCOUNT && slot == VCOUNT; ++i)
            if (vh_vr[i] == 0xff) slot = i;
        if (slot == VCOUNT) {
            slot = 0;
            for (u32 i = 1; i < VCOUNT; ++i)
                if (vh_last[i] < vh_last[slot]) slot = i;
            const u32 old = vh_vr[slot];
            if (vdirty(old)) {
                vmem(VFIRST + slot, old, true);
                vset_dirty(old, false);
            }
            vr_host[old] = 0xff;
        }
        vh_vr[slot] = static_cast<u8>(k);
        vr_host[k] = static_cast<u8>(VFIRST + slot);
        vh_last[slot] = ++vclock;
        if (load) vmem(VFIRST + slot, k, false);
        return VFIRST + slot;
    }
    void vld(u32 q, u32 r) {
        use(USE_VKEY + r, false);
        const u32 h = vhold(r, true);
        a.orr_16b(q, h, h);
    }
    void vst(u32 q, u32 r) {
        use(USE_VKEY + r, true);
        const u32 h = vhold(r, false);
        a.orr_16b(h, q, q);
        vset_dirty(r, true);
    }
    // The host register that holds VR r, to read; and the one that takes its new value (after any access that may fault: its
    // site is made with the old). At most three in one instruction: none takes another's place.
    u32 vsrc(u32 r) {
        use(USE_VKEY + r, false);
        return vhold(r, true);
    }
    u32 vdst(u32 r) {
        use(USE_VKEY + r, true);
        const u32 h = vhold(r, false);
        vset_dirty(r, true);
        return h;
    }
    void fld(u32 d, u32 r) { vld(d, FKEY + r); }
    void fst(u32 d, u32 r) { vst(d, FKEY + r); }
    // The dirty ones to memory, on a path that leaves (the state the code after it sees unchanged).
    // D1 is set here whatever it held, and the flag left as it was: this may be one side of a
    // branch, and the other side must not count on D1.
    void vflush() {
        if (!any_vdirty()) return;
        const bool was = d1_vbase;
        bool base = false;
        for (u32 k = 0; k < VKEYS; ++k) {
            if (!vdirty(k)) continue;
            if (k >= FKEY) a.str_d(vr_host[k], CPU, fpr(k - FKEY));
            else {
                if (!base) add_const(D1, CPU, L.vr), base = true;
                a.str_q(vr_host[k], D1, 16 * k);
            }
        }
        d1_vbase = was;
    }
    // ... and on the path that goes on: memory holds them from here (at an instruction's start,
    // before any branch in its code).
    void vclean() {
        vflush();
        vr_dirty[0] = vr_dirty[1] = vr_dirty[2] = 0;
    }
    // After a call: nothing cached (memory holds every one: vclean first).
    void vforget() {
        std::memset(vr_host, 0xff, sizeof vr_host);
        std::memset(vh_vr, 0xff, sizeof vh_vr);
        vr_flat[0] = vr_flat[1] = 0; // (the call may have written any)
    }
    // VMX arithmetic rounds to nearest whatever FPSCR[RN] says; a chain in another RN runs the host's
    // FPCR in that mode (ci::engine::enter): around a VMX op that rounds, nearest where it is not
    // (the FPCR kept in D0, whether it was changed in T4).
    void vmx_nearest_begin() {
        a.mrs_fpcr(D0);
        a.and_imm(T4, D0, 3ull << 22);
        const u32 skip = a.cbz(T4, 0, true);
        a.and_imm(T3, D0, ~(3ull << 22));
        a.msr_fpcr(T3);
        a.bind(skip, a.pos());
    }
    void vmx_nearest_end() {
        const u32 skip = a.cbz(T4, 0, true);
        a.msr_fpcr(D0);
        a.bind(skip, a.pos());
    }
    u32 fpr(u32 r) const { return L.fpr + 8 * r; }
    // CR1 for a record form: FPSCR's top four bits.
    void fp_record(u32 op) {
        if (!(op & 1)) return;
        a.ldr_off(T0, CPU, L.fpscr, 4);
        a.lsr_imm(T0, T0, 28, false);
        a.str_off(T0, CPU, L.crf + 1, 1);
    }
