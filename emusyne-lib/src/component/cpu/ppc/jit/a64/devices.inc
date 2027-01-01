    // A device's access (the CI's I/O cell): the layout's io_access helper, called with the guest
    // registers in memory; where it does not complete, out at the instruction for the interpreter.
    result emit_io(u32 op, u64 cia, u32 index) {
        access k;
        const op_entry *e = PPC::decode(op);
        static const bool no_call = test_env("XBOX360_JIT_NO_IO_CALL") != nullptr;
        if (no_call || !L.io_access || !e || !access_of(e->id, k)) return result::end_before;
        cr_sync(); // the device's call clobbers CRSNAP
        const u32 rd = f_rd(op), ra = f_ra(op);
        // Every guest register to memory; those in caller-saved host registers let go, and those the
        // helper writes there (rD of a load, an update form's rA) too.
        write_back();
        dirty = 0;
        vr_dirty[0] = vr_dirty[1] = vr_dirty[2] = 0;
        evicted = true; // a loop with a device access does not keep its registers
        for (u32 g = 0; g < 32; ++g) {
            if (host[g] == 0xff) continue;
            if (host[g] <= 8 || (!k.store && g == rd) || (k.update && g == ra)) {
                free_regs[free_count++] = host[g];
                host[g] = 0xff;
                loaded &= ~(1u << g);
            }
        }
        // A specialized cell (io_spec, free running): its address as the helper forms it, from the
        // registers in memory, against the one it was specialized at; where they match, the register's
        // word in host memory read (load-acquire) or, a task priority, written (store-release), with no
        // call, the registers' state as the call leaves it. Elsewhere, and where a task priority's
        // write would let a pending interrupt through, the machine's path below.
        u32 spec_done = ~0u;
        const io_spec spec = cur_spec;
        // The controller's other words by their offsets from the task priority's (one block).
        const auto offset_of = [&](const void *p) { return p ? static_cast<i64>(static_cast<const u8 *>(p) - static_cast<const u8 *>(spec.word)) : -1; };
        const i64 off_check = offset_of(spec.check), off_tally = offset_of(spec.tally);
        const bool iic_ok = (spec.kind == io_spec::READ || (off_check >= 0 && off_check < 4096 && off_check % 8 == 0)) &&
                            (!spec.tally || (off_tally >= 0 && off_tally < 4096 && off_tally % 4 == 0)) &&
                            ((spec.kind != io_spec::ACK && spec.kind != io_spec::EOI) || spec.tally);
        const bool shape_ok = spec.kind == io_spec::READ ? !k.store
                              : spec.kind == io_spec::ACK ? !k.store && !k.rev && !k.sign && k.size == 8
                                                          : k.store && !k.rev && k.size == 8;
        if (free && spec.kind != io_spec::NONE && shape_ok && iic_ok && (spec.count == 1 || std::has_single_bit(spec.ea_stride))) {
            const u32 rb = f_rb(op);
            if (ra == 0 && !k.update) a.movz(T0, 0, 0);
            else a.ldr_off(T0, CPU, L.gpr + 8 * ra, 8);
            if (k.indexed) {
                a.ldr_off(T1, CPU, L.gpr + 8 * rb, 8);
                a.add(T0, T0, T1);
            } else {
                add_const(T0, T0, k.ds ? static_cast<i16>(op & 0xfffc) : f_simm(op));
            }
            if (!sf) a.uxtw(T0, T0);
            a.mov_imm(T1, spec.ea);
            u32 other, other2 = ~0u;
            if (spec.count > 1) {
                // One of a run: the offset from the first, within the run and exactly on a register;
                // its index times the words' stride on to the first word.
                a.sub(T1, T0, T1);
                a.mov_imm(T2, static_cast<u64>(spec.count) * spec.ea_stride);
                a.cmp(T1, T2);
                other = a.b_cond(HS);
                // (The stride a power of two: the machine's runs are pages.)
                a.lsr_imm(T3, T1, static_cast<u32>(std::countr_zero(spec.ea_stride)));
                a.and_imm(T4, T1, spec.ea_stride - 1);
                other2 = a.cbnz(T4, 0, true); // not exactly on a register
                a.mov(T1, T3); // the index, for the signal
                a.mov_imm(T2, spec.word_stride);
                a.mul(T3, T3, T2);
                a.mov_imm(T2, reinterpret_cast<u64>(spec.word));
                a.add(T2, T2, T3);
            } else {
                a.cmp(T0, T1);
                other = a.b_cond(NE);
                a.mov_imm(T2, reinterpret_cast<u64>(spec.word));
            }
            u32 to_machine = ~0u;
            // An end of interrupt: one fewer in service (the thread's own count, so plain); with none,
            // the machine's path (it reports that).
            const auto end_of_interrupt = [&] {
                a.ldr_off(D0, T2, static_cast<u32>(off_tally), 4);
                to_machine = a.cbz(D0, 0, false);
                a.sub_imm(D0, D0, 1, false);
                a.str_off(D0, T2, static_cast<u32>(off_tally), 4);
            };
            if (spec.kind == io_spec::READ) {
                a.ldar(T3, T2, k.size == 8);
                if (k.rev) {
                    if (k.size == 4) a.rev32(T3, T3);
                    else if (k.size == 8) a.rev64(T3, T3);
                }
                if (k.sign && k.size == 4) a.sxtw(T3, T3);
                a.str_off(T3, CPU, L.gpr + 8 * rd, 8);
            } else if (spec.kind == io_spec::ACK) {
                // The highest pending vector not fresh (bit 0 is none: no vector 0) above the task
                // priority's low byte leaves pending (an atomic clear: other threads raise theirs at
                // the same time, atomically), one more in service; else 0x7C. Nothing it changes can
                // make a vector deliverable: the version stays.
                a.add_imm(T4, T2, static_cast<u32>(off_check));
                a.ldar(D1, T4);
                a.lsr_imm(D0, D1, 32);
                a.bic(D1, D1, D0, false);
                a.and_imm(D1, D1, 0xfffffffeu, false);
                a.movz(T3, 0x7c, 0);
                const u32 none = a.cbz(D1, 0, false);
                a.clz(D1, D1, false);
                a.movz(D0, 31, 0, false);
                a.sub(D1, D0, D1, false); // its bit
                a.ldar(D0, T2);
                a.and_imm(D0, D0, 0xff, false);
                a.lsl_imm(T4, D1, 2, false); // the vector
                a.cmp(T4, D0, false);
                const u32 low = a.b_cond(LS);
                a.mov(T3, T4);
                a.movz(D0, 1, 0, false);
                a.lslv(D0, D0, D1, false);
                a.add_imm(T4, T2, static_cast<u32>(off_check));
                a.stclrl_w(D0, T4);
                a.ldr_off(D0, T2, static_cast<u32>(off_tally), 4);
                a.add_imm(D0, D0, 1, false);
                a.str_off(D0, T2, static_cast<u32>(off_tally), 4);
                a.bind(none, a.pos());
                a.bind(low, a.pos());
                a.str_off(T3, CPU, L.gpr + 8 * rd, 8);
            } else if (spec.kind == io_spec::EOI) {
                end_of_interrupt();
            } else {
                if (spec.tally) end_of_interrupt(); // +0x68: an end of interrupt that sets the priority
                // The highest pending vector not fresh, above the new priority's low byte: let through.
                a.ldr_off(T3, CPU, L.gpr + 8 * rd, 8);
                a.add_imm(T4, T2, static_cast<u32>(off_check));
                a.ldar(D1, T4);
                a.lsr_imm(D0, D1, 32);
                a.bic(D1, D1, D0, false);
                const u32 none = a.cbz(D1);
                a.clz(D1, D1, false);
                a.movz(D0, 31, 0, false);
                a.sub(D1, D0, D1, false);
                a.lsl_imm(D1, D1, 2, false);
                a.and_imm(D0, T3, 0xff, false);
                a.cmp(D1, D0, false);
                const u32 through = a.b_cond(HI);
                a.bind(none, a.pos());
                a.stlr(T3, T2);
                if (k.update) a.str_off(T0, CPU, L.gpr + 8 * ra, 8);
                ++specialized;
                device_count();
                spec_done = a.b();
                // An interrupt let through: the write, the thread's version incremented (so the loop
                // looks at the controller again), and on after the instruction for it to be taken
                // (leave_ee, as mtmsrd's: natively free running, else by the loop), the registers
                // already in memory.
                a.bind(through, a.pos());
                device_count();
                a.stlr(T3, T2);
                if (k.update) a.str_off(T0, CPU, L.gpr + 8 * ra, 8);
                a.mov_imm(D0, reinterpret_cast<u64>(spec.signal));
                if (spec.count > 1) a.add(D0, D0, T1, true, 2);
                a.movz(T4, 1, 0, false);
                a.stadd_w(T4, D0);
                leave_ee(sf ? cia + 4 : ((cia + 4) & 0xffffffffull));
                a.bind(other, a.pos());
                if (other2 != ~0u) a.bind(other2, a.pos());
                if (to_machine != ~0u) a.bind(to_machine, a.pos());
                goto machine_path;
            }
            if (k.update) a.str_off(T0, CPU, L.gpr + 8 * ra, 8);
            ++specialized;
            device_count();
            spec_done = a.b();
            a.bind(other, a.pos());
            if (other2 != ~0u) a.bind(other2, a.pos());
            if (to_machine != ~0u) a.bind(to_machine, a.pos());
        }
    machine_path:
        // x30 (the run loop's return) kept over the call; sp stays 16-aligned.
        a.sub_imm(SP, SP, 16);
        a.str_off(30, SP, 0, 8);
        calls.push_back(op);
        a.mov(0, CPU);
        a.mov(1, RS);
        a.mov_imm(2, io_shape(op, {k.size, k.sign, k.rev, k.store, k.ds, k.indexed, k.update}, sf));
        a.mov_imm(D0, reinterpret_cast<u64>(L.io_access_on));
        budget_out();
        call_c(0);
        budget_in();
        vforget(); // the call clobbered v16-v31
        d1_vbase = false;
        a.ldr_off(30, SP, 0, 8);
        a.add_imm(SP, SP, 16);
        const u32 completed = a.cbnz(0, 0, true);
        refund(index - 1); // this instruction and everything after it
        store_pc(T0, cia);
        a.mov_imm(T0, L.exit_interp);
        a.str_off(T0, RS, L.rs_exit, 1);
        leave();
        a.bind(completed, a.pos());
        go_on_in();
        if (spec_done != ~0u) a.bind(spec_done, a.pos());
        return result::done;
    }
