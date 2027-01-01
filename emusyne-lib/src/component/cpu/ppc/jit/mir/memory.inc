// A device's access (the CI's I/O cell, the direct tier's machine path): the layout's io_access
// helper, called with the guest registers in memory (all written back first); rD of a load and an
// update form's rA read back from there. Where it does not complete, out at the instruction for
// the interpreter (it and everything after it refunded).
front::result front::emit_io(u32 op, u32 index) {
    static const bool no_call = test_env("XBOX360_JIT_NO_IO_CALL") != nullptr;
    access_desc k;
    if (no_call || !L.io_access || !describe_access(op, k)) return result::end_before;
    const u32 rd = f_rd(op), ra = f_ra(op), rb = f_rb(op);
    // A specialized access (io_spec, free running; the direct tier's): its address against the one
    // it was specialized at; where they match, the register's word in host memory read (acquire)
    // or, a task priority, written (release), with no call. Elsewhere, and where a task priority's
    // write lets a pending interrupt through, the machine's path below. (Acquire and release are a
    // full fence after the load and before the store here; the atomic updates CAS loops.)
    const io_spec spec = cur_spec;
    const auto offset_of = [&](const void *p) { return p ? static_cast<i64>(static_cast<const u8 *>(p) - static_cast<const u8 *>(spec.word)) : -1; };
    const i64 off_check = offset_of(spec.check), off_tally = offset_of(spec.tally);
    const bool iic_ok = (spec.kind == io_spec::READ || (off_check >= 0 && off_check < 4096 && off_check % 8 == 0)) &&
                        (!spec.tally || (off_tally >= 0 && off_tally < 4096 && off_tally % 4 == 0)) &&
                        ((spec.kind != io_spec::ACK && spec.kind != io_spec::EOI) || spec.tally);
    const bool shape_ok = spec.kind == io_spec::READ ? !k.store
                          : spec.kind == io_spec::ACK ? !k.store && !k.rev && !k.sign && k.size == 8
                                                      : k.store && !k.rev && k.size == 8;
    // XBOX360_JIT_MIR_SPEC=mask: only these kinds (bit 1 READ, 2 PRIORITY, 4 ACK, 8 EOI) take the
    // fast path (to bisect); default all.
    static const u32 spec_kinds = [] {
        const char *v = test_env("XBOX360_JIT_MIR_SPEC");
        return v ? static_cast<u32>(std::strtoul(v, nullptr, 0)) : 0xfu;
    }();
    const bool kind_on = spec.kind != io_spec::NONE && (spec_kinds >> (spec.kind - 1) & 1);
    const bool fast = free && kind_on && shape_ok && iic_ok && (spec.count == 1 || std::has_single_bit(spec.ea_stride));
    MIR_label_t spec_done{};
    if (fast) {
        spec_done = label();
        const MIR_label_t to_machine = label();
        const bool zero = ra == 0 && !k.update;
        const i64 disp = k.ds ? static_cast<i16>(op & 0xfffc) : f_simm(op);
        MIR_reg_t ea = zero ? op2(MIR_MOV, k.indexed ? R(g[rb]) : K(disp)) : op3(MIR_ADD, R(g[ra]), k.indexed ? R(g[rb]) : K(disp));
        if (!sf) ea = zext32(R(ea));
        MIR_reg_t word, index{};
        if (spec.count > 1) {
            // One of a run: the offset from the first, within the run and exactly on a register.
            const MIR_reg_t rel = op3(MIR_SUB, R(ea), KU(spec.ea));
            br3(MIR_UBGE, to_machine, R(rel), KU(static_cast<u64>(spec.count) * spec.ea_stride));
            br3(MIR_BNE, to_machine, R(op3(MIR_AND, R(rel), KU(spec.ea_stride - 1))), K(0));
            index = op3(MIR_URSH, R(rel), K(std::countr_zero(spec.ea_stride)));
            word = op3(MIR_ADD, R(op3(MIR_MUL, R(index), KU(spec.word_stride))), KU(reinterpret_cast<u64>(spec.word)));
        } else {
            br3(MIR_BNE, to_machine, R(ea), KU(spec.ea));
            word = op2(MIR_MOV, KU(reinterpret_cast<u64>(spec.word)));
        }
        const auto fence = [&] { put(MIR_new_insn(ctx, MIR_FENCE)); };
        // An atomic update of the 32-bit word at p: new = f(old), by compare and swap.
        const auto atomic32 = [&](MIR_reg_t p, auto &&f) {
            const MIR_label_t again = label();
            bind(again);
            const MIR_reg_t old = ld(MIR_T_U32, 0, p);
            const MIR_reg_t got = T();
            put(MIR_new_insn(ctx, MIR_CASALS, R(got), R(old), R(f(old)), M(MIR_T_U32, 0, p)));
            br3(MIR_BNE, again, R(got), R(old));
        };
        // An end of interrupt: one fewer in service (the thread's own count, so plain); with none,
        // the machine's path (it reports that).
        const auto end_of_interrupt = [&] {
            const MIR_reg_t n = ld(MIR_T_U32, off_tally, word);
            br3(MIR_BEQ, to_machine, R(n), K(0));
            st(MIR_T_U32, off_tally, word, R(op3(MIR_SUB, R(n), K(1))));
        };
        // The highest pending vector not fresh (bit 0 none), its bit; 0 where none.
        const auto pending = [&](bool skip_zero) {
            const MIR_reg_t chk = ld(MIR_T_I64, off_check, word);
            fence();
            MIR_reg_t p = op3(MIR_AND, R(chk), R(op3(MIR_XOR, R(op3(MIR_URSH, R(chk), K(32))), K(-1))));
            p = op3(MIR_AND, R(p), KU(skip_zero ? 0xfffffffeu : 0xffffffffu));
            return p;
        };
        if (spec.kind == io_spec::READ) {
            MIR_reg_t v = ld(k.size == 8 ? MIR_T_I64 : MIR_T_U32, 0, word);
            fence();
            if (k.rev) {
                if (k.size == 4) v = op2(MIR_BSWAP32, R(v));
                else if (k.size == 8) v = op2(MIR_BSWAP64, R(v));
            }
            if (k.sign && k.size == 4) v = sext32(R(v));
            wr(rd, R(v));
        } else if (spec.kind == io_spec::ACK) {
            // The highest pending vector above the task priority's low byte leaves pending (an atomic
            // clear), one more in service; else 0x7C.
            const MIR_reg_t result = op2(MIR_MOV, K(0x7c));
            const MIR_label_t none = label();
            const MIR_reg_t p = pending(true);
            br3(MIR_BEQ, none, R(p), K(0));
            const MIR_reg_t bit = op3(MIR_SUB, K(31), R(op2(MIR_CLZS, R(p))));
            const MIR_reg_t priority = op3(MIR_AND, R(ld(MIR_T_I64, 0, word)), K(0xff));
            fence();
            const MIR_reg_t vector = op3(MIR_LSH, R(bit), K(2));
            br3(MIR_UBLE, none, R(vector), R(priority));
            I2(MIR_MOV, R(result), R(vector));
            const MIR_reg_t mask = op3(MIR_LSH, K(1), R(bit));
            atomic32(op3(MIR_ADD, R(word), K(off_check)), [&](MIR_reg_t old) { return op3(MIR_AND, R(old), R(op3(MIR_XOR, R(mask), K(-1)))); });
            st(MIR_T_U32, off_tally, word, R(op3(MIR_ADD, R(ld(MIR_T_U32, off_tally, word)), K(1))));
            bind(none);
            wr(rd, R(result));
        } else if (spec.kind == io_spec::EOI) {
            end_of_interrupt();
        } else {
            if (spec.tally) end_of_interrupt(); // an end of interrupt that sets the priority
            // The highest pending vector not fresh, above the new priority's low byte: let through.
            const MIR_reg_t v = op2(MIR_MOV, R(g[rd]));
            const MIR_label_t none = label(), through = label();
            const MIR_reg_t p = pending(false);
            br3(MIR_BEQ, none, R(p), K(0));
            const MIR_reg_t vector = op3(MIR_LSH, R(op3(MIR_SUB, K(31), R(op2(MIR_CLZS, R(p))))), K(2));
            br3(MIR_UBGT, through, R(vector), R(op3(MIR_AND, R(v), K(0xff))));
            bind(none);
            fence();
            st(MIR_T_I64, 0, word, R(v));
            if (k.update) wr(ra, R(ea));
            jmp(spec_done);
            // An interrupt let through: the write, the thread's version incremented (so the loop looks
            // at the controller again), and out after the instruction for the loop to take it (exit
            // ee, as mtmsrd's).
            bind(through);
            fence();
            st(MIR_T_I64, 0, word, R(v));
            if (k.update) wr(ra, R(ea));
            MIR_reg_t signal = op2(MIR_MOV, KU(reinterpret_cast<u64>(spec.signal)));
            if (spec.count > 1) signal = op3(MIR_ADD, R(signal), R(op3(MIR_LSH, R(index), K(2))));
            atomic32(signal, [&](MIR_reg_t old) { return op3(MIR_ADD, R(old), K(1)); });
            write_back();
            leave_with(L.exit_ee, sf ? cia + 4 : ((cia + 4) & 0xffffffffull));
        }
        if (spec.kind != io_spec::PRIORITY) {
            if (k.update) wr(ra, R(ea));
            jmp(spec_done);
        }
        bind(to_machine);
    }
    write_back();
    if (!fast) dirty = 0; // (with a fast path beside it, the registers it left dirty stay so)
    const MIR_reg_t ok = call(L.io_access, {core_itself(), R(rs), KU(io_shape(op, k, sf))});
    const MIR_label_t completed = label();
    br3(MIR_BNES, completed, R(ok), K(0)); // a u32: x0's upper half is not the helper's
    refund(index);
    leave_with(L.exit_interp, cia);
    bind(completed);
    if (!k.store) I2(MIR_MOV, R(g[rd]), M(MIR_T_I64, L.gpr + 8 * rd, cpu));
    if (k.update) I2(MIR_MOV, R(g[ra]), M(MIR_T_I64, L.gpr + 8 * ra, cpu));
    if (spec_done) bind(spec_done);
    return result::done;
}

// The reservation (ppc_ops.cpp's reserve_load and store_conditional, the direct tier's): the
// load-and-reserve records the address (in the mode's width) and the value; the store-conditional,
// where its thread holds the reservation on that address, swaps the value read for its own if
// memory still holds it (one casal on the window, a site of its own: a fault there leaves the
// reservation as it was, for the interpreter's run of the instruction). CR0: EQ where stored, SO.
front::result front::emit_reservation(u32 op, std::string_view name, u32 index) {
    if (PPC::reserve_check()) return result::end_before; // XBOX360_RESERVE_CHECK: the interpreter's
    const u32 rd = f_rd(op), ra = f_ra(op), rb = f_rb(op);
    const bool dword = name == "ldarx" || name == "stdcx."; // (not the second letter: stdcx.'s is a 't')
    const MIR_type_t type = dword ? MIR_T_I64 : MIR_T_U32;
    const MIR_insn_code_t swap = dword ? MIR_BSWAP64 : MIR_BSWAP32;
    const MIR_reg_t ea = ra == 0 ? op2(MIR_MOV, R(g[rb])) : op3(MIR_ADD, R(g[ra]), R(g[rb]));
    const MIR_reg_t off = window_offset(ea);
    const MIR_reg_t key = sf ? ea : off;
    if (name[0] == 'l') {
        const u32 id = site(index);
        MIR_reg_t v = op2(MIR_MOV, marked(MIR_new_mem_op(ctx, type, 0, win, off, 1), id));
        keep_alive(id);
        v = op2(swap, R(v));
        wr(rd, R(v));
        st(MIR_T_I64, L.reserve_ea, cpu, R(key));
        st(MIR_T_I64, L.reserve_value, cpu, R(v));
        st(MIR_T_U8, L.reserved, cpu, K(1));
        if (PPC::strong_order()) put(MIR_new_insn(ctx, MIR_FENCE)); // XBOX360_STRONG_ORDER's test
        return result::done;
    }
    const MIR_reg_t stored = op2(MIR_MOV, K(0));
    const MIR_label_t fail = label(), done = label();
    br3(MIR_BEQ, fail, R(ld(MIR_T_U8, L.reserved, cpu)), K(0));
    br3(MIR_BNE, fail, R(ld(MIR_T_I64, L.reserve_ea, cpu)), R(key));
    {
        const MIR_reg_t expected = op2(swap, R(ld(MIR_T_I64, L.reserve_value, cpu)));
        const MIR_reg_t value = op2(swap, R(g[rd]));
        const MIR_reg_t at = op3(MIR_ADD, R(win), R(off));
        const MIR_reg_t old = T();
        const u32 id = site(index);
        put(MIR_new_insn(ctx, dword ? MIR_CASAL : MIR_CASALS, R(old), R(expected), R(value), marked(M(type, 0, at), id)));
        keep_alive(id);
        I3(MIR_EQ, R(stored), R(old), R(expected));
        jmp(done);
    }
    bind(fail);
    I2(MIR_MOV, R(stored), K(0));
    bind(done);
    // The wake on store-conditionals (PPC::store_wake_mask, set before any code is built), as the direct tier's: a
    // successful one calls into C while a thread is parked on a polled word, with the address as the reservation
    // holds it. (MIR keeps the trace's values across the call; the wake reads no guest register.)
    if (PPC::store_wake_mask) {
        const MIR_label_t no_wake = label();
        br3(MIR_BEQ, no_wake, R(stored), K(0));
        const MIR_reg_t mask_at = op2(MIR_MOV, KU(reinterpret_cast<u64>(PPC::store_wake_mask)));
        br3(MIR_BEQ, no_wake, R(ld(MIR_T_U32, 0, mask_at)), K(0));
        (void)call(reinterpret_cast<const void *>(PPC::store_wake), {KU(reinterpret_cast<u64>(PPC::store_wake_ctx)), R(key)});
        bind(no_wake);
    }
    st(MIR_T_U8, L.reserved, cpu, K(0));
    const MIR_reg_t so = op3(MIR_URSH, R(ld(MIR_T_U32, L.xer, cpu)), K(31));
    st(MIR_T_U8, L.crf, cpu, R(op3(MIR_OR, R(op3(MIR_LSH, R(stored), K(1))), R(so))));
    cmp[0].valid = false;
    return result::done;
}

front::result front::emit_access(u32 op, const access_desc &k, u32 index) {
    const u32 rd = f_rd(op), ra = f_ra(op), rb = f_rb(op);
    const bool zero = !k.update && ra == 0;
    MIR_reg_t ea;
    if (k.indexed) ea = zero ? op2(MIR_MOV, R(g[rb])) : op3(MIR_ADD, R(g[ra]), R(g[rb]));
    else {
        const i64 d = k.ds ? static_cast<i16>(op & 0xfffc) : f_simm(op);
        ea = zero ? op2(MIR_MOV, K(d)) : op3(MIR_ADD, R(g[ra]), K(d));
    }
    const MIR_reg_t off = window_offset(ea);
    const MIR_type_t type = k.size == 1 ? MIR_T_U8 : k.size == 2 ? MIR_T_U16 : k.size == 4 ? MIR_T_U32 : MIR_T_I64;
    const MIR_insn_code_t swap = k.size == 2 ? MIR_BSWAP16 : k.size == 4 ? MIR_BSWAP32 : MIR_BSWAP64;
    // A store's value, made before the site (see site()).
    MIR_op_t stored{};
    if (k.store) {
        stored = R(g[rd]);
        if (k.size > 1 && !k.rev) stored = R(op2(swap, stored));
    }
    const u32 id = site(index);
    const MIR_op_t at = marked(MIR_new_mem_op(ctx, type, 0, win, off, 1), id);
    if (k.store) {
        I2(MIR_MOV, at, stored);
        keep_alive(id);
    } else {
        MIR_reg_t v = op2(MIR_MOV, at);
        keep_alive(id);
        if (k.size > 1 && !k.rev) v = op2(swap, R(v));
        if (k.sign && k.size == 2) v = op2(MIR_EXT16, R(v));
        if (k.sign && k.size == 4) v = op2(MIR_EXT32, R(v));
        wr(rd, R(v));
    }
    // Rule 4: an update form's base written after the access.
    if (k.update) wr(ra, R(ea));
    return result::done;
}
