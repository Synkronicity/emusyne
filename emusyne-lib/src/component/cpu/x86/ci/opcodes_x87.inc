// D8-DF. Without a coprocessor the CPU still fetches the operand address and reads it, then does
// nothing.

template<variants V>
void core<V>::ins_esc(core *cpu) {
    if (!traits::isa386) {
        cpu->fetch_modrm();
        if (!cpu->d.ea_is_reg) cpu->read_rm16();
        cpu->d.cyc += 2;
        return;
    }
    [[clang::always_inline]] esc_387(cpu);
}

template<variants V>
u64 core<V>::fpu_rd64(u32 seg, u32 off) {
    return fpu_rd64_impl<false>(seg, off);
}

template<variants V>
template<bool GuardedFlatHost>
u64 core<V>::fpu_rd64_impl(u32 seg, u32 off) {
#if defined(PC_CI_RAW_ONLY) && defined(PC_CI_RAW_WINDOW) && X86_CI_RAW_SITES
    if constexpr (GuardedFlatHost)
        return cached_read<u64, true, false, true>(seg, off);
#endif
    span_chk(seg, off, 8);
    // The two bus pieces are architecturally ordered low then high.
    const u32 lo = cached_read<u32, GuardedFlatHost, false, GuardedFlatHost>(seg, off);
    const u32 hi = cached_read<u32, GuardedFlatHost, false, GuardedFlatHost>(seg, off + 4);
    return static_cast<u64>(lo) | (static_cast<u64>(hi) << 32);
}

template<variants V>
void core<V>::fpu_wr64(u32 seg, u32 off, u64 val) {
    fpu_wr64_impl<false>(seg, off, val);
}

template<variants V>
template<bool GuardedFlatHost>
void core<V>::fpu_wr64_impl(u32 seg, u32 off, u64 val) {
#if defined(PC_CI_RAW_ONLY) && defined(PC_CI_RAW_WINDOW_WRITES) && X86_CI_RAW_SITES
    if constexpr (GuardedFlatHost) {
        cached_write<u64, true, false, true>(seg, off, val);
        return;
    }
#endif
    mem_probe(seg, off, 8, true);
    cached_write<u32, GuardedFlatHost, false, GuardedFlatHost>(
        seg, off, static_cast<u32>(val));
    cached_write<u32, GuardedFlatHost, false, GuardedFlatHost>(
        seg, off + 4, static_cast<u32>(val >> 32));
}

template<variants V>
floatx80 core<V>::fpu_rd80(u32 seg, u32 off) {
    mem_probe(seg, off, 10, false);
    floatx80 r;
    r.low = fpu_rd64(seg, off);
    r.high = rd16(seg, off + 8);
    return r;
}

template<variants V>
void core<V>::fpu_wr80(u32 seg, u32 off, X87::core::value value) {
    mem_probe(seg, off, 10, true);
    const floatx80 val = fpu.to_x80(value);
    fpu_wr64(seg, off, val.low);
    wr16(seg, off + 8, val.high);
}

// FSTENV/FSAVE. The 387 lays the environment out in one of two widths chosen by the operand size;
// the protected-mode forms carry real selectors where the real-mode forms pack the high bits of
// the 20-bit physical addresses in with the opcode.
template<variants V> template<typename Access>
void core<V>::fpu_env_store(Access &access, u32 seg, u32 off, bool with_regs) {
    bool pm = (regs.CR0 & 1) && !regs.F.VM;
    if (access.osize32()) {
        // The host's x87 stores them: the tags of non-empty registers from their contents, and the
        // reserved upper halves of the control, status and tag words, and of FDS, as ones.
        const u32 reserved = host_fp_errors ? 0xFFFF0000u : 0;
        access.template write<u32>(seg, off + 0, reserved | fpu.cw);
        access.template write<u32>(seg, off + 4, reserved | fpu.status());
        access.template write<u32>(seg, off + 8, reserved | (host_fp_errors ? fpu.content_tag_word() : fpu.tag_word()));
        access.template write<u32>(seg, off + 12, fpu.ins_off);
        access.template write<u32>(seg, off + 16, pm ? (static_cast<u32>(fpu.ins_sel) | (static_cast<u32>(fpu.opcode) << 16))
                               : (((fpu.ins_off >> 4) & 0xFFFF000u) | fpu.opcode));
        access.template write<u32>(seg, off + 20, fpu.data_off);
        access.template write<u32>(seg, off + 24, pm ? reserved | fpu.data_sel : ((fpu.data_off >> 4) & 0xFFFF000u));
        off += 28;
    } else {
        access.template write<u16>(seg, off + 0, fpu.cw);
        access.template write<u16>(seg, off + 2, fpu.status());
        access.template write<u16>(seg, off + 4, fpu.tag_word());
        access.template write<u16>(seg, off + 6, static_cast<u16>(fpu.ins_off));
        access.template write<u16>(seg, off + 8, pm ? fpu.ins_sel
                              : static_cast<u16>(((fpu.ins_off >> 4) & 0xF000u) | fpu.opcode));
        access.template write<u16>(seg, off + 10, static_cast<u16>(fpu.data_off));
        access.template write<u16>(seg, off + 12, pm ? fpu.data_sel : static_cast<u16>((fpu.data_off >> 4) & 0xF000u));
        off += 14;
    }
    if (!with_regs) {
        // FSTENV masks everything as a side effect, so the handler cannot be re-entered.
        fpu.set_cw(fpu.cw | 0x3F);
        native_mask_refresh();
        return;
    }
    for (u32 i = 0; i < 8; i++) {
        const floatx80 value = fpu.raw(i);
        access.write64(seg, off, value.low);
        access.template write<u16>(seg, off + 8, value.high);
        off += 10;
    }
    fpu.init(); // FSAVE reinitialises the stack but leaves the stored register bytes
    native_mask_refresh(); // CW resets to 0x037F
}

template<variants V> template<typename Access>
void core<V>::fpu_env_load(Access &access, u32 seg, u32 off, bool with_regs) {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    const u32 source_off = off;
#endif
    bool pm = (regs.CR0 & 1) && !regs.F.VM;
    u16 tw, ncw, nsw, nins_sel, nopcode, ndata_sel;
    u32 nins_off, ndata_off;
    floatx80 nst[8]{};
    if (access.osize32()) {
        ncw = static_cast<u16>(access.template read<u32>(seg, off + 0));
        nsw = static_cast<u16>(access.template read<u32>(seg, off + 4));
        tw = static_cast<u16>(access.template read<u32>(seg, off + 8));
        nins_off = access.template read<u32>(seg, off + 12);
        u32 v = access.template read<u32>(seg, off + 16);
        nins_sel = pm ? static_cast<u16>(v) : 0;
        nopcode = static_cast<u16>(pm ? (v >> 16) : (v & 0x7FF));
        ndata_off = access.template read<u32>(seg, off + 20);
        ndata_sel = pm ? static_cast<u16>(access.template read<u32>(seg, off + 24)) : 0;
        off += 28;
    } else {
        ncw = access.template read<u16>(seg, off + 0);
        nsw = access.template read<u16>(seg, off + 2);
        tw = access.template read<u16>(seg, off + 4);
        nins_off = access.template read<u16>(seg, off + 6);
        u16 v = access.template read<u16>(seg, off + 8);
        nins_sel = pm ? v : 0;
        nopcode = static_cast<u16>(v & 0x7FF);
        ndata_off = access.template read<u16>(seg, off + 10);
        ndata_sel = pm ? access.template read<u16>(seg, off + 12) : 0;
        off += 14;
    }
    if (with_regs) {
        for (u32 i = 0; i < 8; i++) {
            nst[i] = access.read80(seg, off);
            off += 10;
        }
    }

    // FLDENV/FRSTOR are loads: a late page fault restarts with the old status, TOP, pointers,
    // control word, tags, and register payload.
    fpu.set_status(nsw);
    fpu.ins_off = nins_off; fpu.ins_sel = nins_sel; fpu.opcode = nopcode;
    fpu.data_off = ndata_off; fpu.data_sel = ndata_sel;
    if (with_regs)
        for (u32 i = 0; i < 8; i++) fpu.set_raw_x80(i, nst[i], X87::TAG_valid);
    fpu.set_tag_word(tw);
    fpu.set_cw(ncw);
    native_mask_refresh();
}

// FBLD/FBSTP: 18 packed BCD digits plus a sign byte. Out-of-range values store the indefinite
// pattern rather than wrapping.
template<variants V> template<typename Access>
void core<V>::fpu_bcd_load(Access &access, u32 seg, u32 off) {
    u8 digits[9];
    for (u32 i = 0; i < 9; i++) digits[i] = access.template read<u8>(seg, off + i);
    const bool negative = (access.template read<u8>(seg, off + 9) & 0x80) != 0;
    u64 v = 0;
    for (i32 i = 8; i >= 0; i--) {
        const u8 b = digits[i];
        v = v * 100 + (b >> 4) * 10 + (b & 0x0F);
    }
    X87::core::value r = fpu.from_i64(static_cast<i64>(v));
    if (negative) r = fpu.negate(r);
    fpu.load_push(r);
}

template<variants V> template<typename Access>
void core<V>::fpu_bcd_store(Access &access, u32 seg, u32 off) {
    // A store that faults leaves the status word as it was, as the other x87 stores do.
    const u16 status_before = fpu.sw;
    std::array<u8, 10> bytes{};
    X87::core::value v;
    if (!fpu.read(0, v)) {
        bytes[8] = bytes[9] = 0xFF;
    } else {
        const u16 sw_before = fpu.sw;
        i64 n = fpu.to_int64(v, false);
        bool bad = ((fpu.sw ^ sw_before) & X87::SW_IE) != 0;
        bool neg = n < 0;
        u64 mag = neg ? static_cast<u64>(-n) : static_cast<u64>(n);
        if (bad || mag >= 1000000000000000000ULL) {
            fpu.raise(X87::SW_IE);
            for (u32 i = 7; i < 10; i++) bytes[i] = 0xFF;
        } else {
            for (u32 i = 0; i < 9; i++) {
                u8 lo = static_cast<u8>(mag % 10); mag /= 10;
                u8 hi = static_cast<u8>(mag % 10); mag /= 10;
                bytes[i] = static_cast<u8>(lo | (hi << 4));
            }
            bytes[9] = neg ? 0x80 : 0x00;
        }
    }
    const u16 converted = fpu.sw;
    fpu.sw = status_before;
    for (u32 i = 0; i < 10; i++) access.template write<u8>(seg, off + i, bytes[i]);
    fpu.sw = converted;
    fpu.pop();
}

template<variants V>
void core<V>::fpu_op_st0(u32 rf, X87::core::value b, bool wide_source) {
    X87::core::value a;
    fpu.read(0, a);
    if (rf == X87::OP_cmp || rf == X87::OP_cmpp) {
        fpu.compare(a, b, false);
        if (rf == X87::OP_cmpp) fpu.pop();
        return;
    }
    const bool wide = fpu.native_precision == X87::core::NATIVE_FP32 && wide_source;
    const X87::core::value r = fpu.arith(rf, a, b, wide);
    if (host_fp_errors && fpu.precomputation_unmasked()) return;
    fpu.set(0, r, wide);
}

// ST(i) <- ST(i) op ST(0); the DC/DE register encodings reverse sub and div
template<variants V>
void core<V>::fpu_op_sti(u32 rf, u32 i, bool do_pop) {
    static const u8 rev[8] = {X87::OP_add, X87::OP_mul, X87::OP_cmp, X87::OP_cmpp, X87::OP_subr, X87::OP_sub, X87::OP_divr, X87::OP_div};
    X87::core::value a, b;
    fpu.read(i, a);
    fpu.read(0, b);
    u32 op = rev[rf];
    if (op == X87::OP_cmp || op == X87::OP_cmpp) {
        fpu.compare(a, b, false);
    } else {
        const X87::core::value r = fpu.arith(op, a, b);
        if (host_fp_errors && fpu.precomputation_unmasked()) return;
        fpu.set(i, r);
    }
    if (do_pop) fpu.pop();
}

template<variants V>
template<i32 FixedOpcode, i32 FixedRegister, i32 FixedSubop, u8 MemoryGuard>
void core<V>::esc_387_impl(core *cpu) {
    static_assert(MemoryGuard <= 2);
    static_assert(MemoryGuard == 0 || FixedRegister == 0);
    x87_access<false, MemoryGuard> access{cpu};
    const bool was_narrow = cpu->fpu.native_wide_mask == 0;
    [[clang::always_inline]] esc_387_body<FixedOpcode, FixedRegister, FixedSubop>(cpu, access);
    if (was_narrow != (cpu->fpu.native_wide_mask == 0)) cpu->native_mask_refresh();
}

template<variants V>
template<i32 FixedOpcode, i32 FixedRegister, i32 FixedSubop, typename Access>
void core<V>::esc_387_body(core *cpu, Access &access) {
    const bool clean = host_fp_errors && !cpu->fpu.pending();
    [[clang::always_inline]] esc_387_operation<FixedOpcode, FixedRegister, FixedSubop>(cpu, access);
    if (clean && cpu->fpu.pending() && cpu->x87_note_publication == X87::core::NOTE_NONE) [[unlikely]]
        x87_note_error_source<FixedOpcode>(cpu, access);
}

// An instruction that leaves an unmasked exception pending names itself and its operand in the
// pointers, as the hardware's FIP/FOP/FDP do for the #MF handler. Control and environment
// instructions, FLDCW unmasking a latched exception and FLDENV/FRSTOR, leave them as they are.
template<variants V>
template<i32 FixedOpcode, typename Access>
void core<V>::x87_note_error_source(core *cpu, Access &access) {
    u8 op, m;
    bool is_reg;
    u32 seg = 0, off = 0;
    if constexpr (Access::direct) {
        const auto &cell = *access.cell;
        op = FixedOpcode >= 0 ? static_cast<u8>(FixedOpcode) : cell.opcode;
        m = cell.modrm;
        is_reg = cell.ea.is_reg;
        if (!is_reg) {
            seg = cell.seg_override < 0 ? u32(cell.ea.default_seg) : u32(cell.seg_override);
            off = access.offset();
        }
    } else {
        op = FixedOpcode >= 0 ? static_cast<u8>(FixedOpcode) : cpu->d.opcode;
        m = cpu->d.modrm;
        is_reg = cpu->d.ea_is_reg;
        seg = cpu->d.ea_seg;
        off = cpu->d.ea_off;
    }
    const u32 rf = (m >> 3) & 7;
    if (!is_reg && ((op == 0xD9 && rf >= 4) || (op == 0xDD && rf >= 4))) return;
    const bool lin = !((cpu->regs.CR0 & 1) && !cpu->regs.F.VM);
    cpu->fpu.opcode = static_cast<u16>(((op & 7) << 8) | m);
    cpu->fpu.ins_sel = cpu->regs.CS;
    cpu->fpu.ins_off = lin ? cpu->segd[SEG_CS].base + access.eip() : access.eip();
    if (!is_reg) {
        cpu->fpu.data_off = lin ? cpu->segd[seg].base + off : off;
        cpu->fpu.data_sel = seg == SEG_ES ? cpu->regs.ES : seg == SEG_CS ? cpu->regs.CS : seg == SEG_SS                                              ? cpu->regs.SS
                       : seg == SEG_DS                                              ? cpu->regs.DS : seg == SEG_FS                                              ? cpu->regs.FS : cpu->regs.GS;
    }
}

template<variants V>
template<i32 FixedOpcode, i32 FixedRegister, i32 FixedSubop, typename Access>
void core<V>::esc_387_operation(core *cpu, Access &access) {
    if (cpu->regs.CR0 & 0x0C) access.template fault<0>(7); // EM (emulation) or TS (task switched) -> #NM, no state touched
    if constexpr (Access::direct) {
    } else if constexpr (FixedOpcode >= 0 && (traits::timing_p5 || traits::timing_p6)) {
        const decoded_cell &cell = *cpu->executing_cell;
        cpu->d.seg_override = cell.seg_override;
        cpu->d.osize32 = cell.osize32;
        cpu->d.modrm = cell.modrm;
        if constexpr (FixedRegister)
            cpu->d.ea_is_reg = true;
        else
            cpu->calculate_decoded_ea(cell.ea);
    } else {
        cpu->fetch_modrm();
    }
    const u8 op = FixedOpcode >= 0 ? static_cast<u8>(FixedOpcode) : cpu->d.opcode;
    const u8 m = [&] { if constexpr(Access::direct) return access.cell->modrm;
                         else return cpu->d.modrm; }();
#if defined(PC_CI_RUNTIME_PROFILES)
    cpu->fpu.profile_instruction(op, m);
#endif
    const u32 rf = FixedSubop >= 0 ? static_cast<u32>(FixedSubop) : (m >> 3) & 7;
    const bool is_reg = FixedRegister >= 0 ? FixedRegister != 0 : cpu->d.ea_is_reg;
    u32 seg = 0, off = 0;
    if constexpr (Access::direct) {
        if constexpr (!FixedRegister) {
            const auto &cell = *access.cell;
            const auto &ea = cell.ea;
            seg = cell.seg_override < 0 ? u32(ea.default_seg) : u32(cell.seg_override);
            off = access.offset();
        }
    } else { seg = cpu->d.ea_seg; off = cpu->d.ea_off; }

    // The no-wait FN forms run even with an exception asserting: that is how a handler clears it.
    // They and the three environment loads also leave the last-instruction bookkeeping alone.
    const bool no_wait = is_reg
        ? ((op == 0xDB && m >= 0xE0 && m <= 0xE4) || (op == 0xDF && m == 0xE0))
        : ((op == 0xD9 && (rf == 6 || rf == 7)) || (op == 0xDD && (rf == 6 || rf == 7)));
    if (cpu->fpu.pending() && !no_wait) access.error(); // reported at the FPU instruction AFTER the fault

    const bool keep_ptrs = no_wait || cpu->x87_note_publication == X87::core::NOTE_NONE ||
                           (!is_reg && ((op == 0xD9 && (rf == 4 || rf == 5)) ||
                                        (op == 0xDD && rf == 4)));
    // FSTENV/FSAVE report selector:offset in protected mode, but the 20-bit LINEAR address of the
    // instruction and its operand in real mode
    const bool lin = !((cpu->regs.CR0 & 1) && !cpu->regs.F.VM);
    const auto note_ptrs = [&] {
        if (keep_ptrs) return;
        cpu->fpu.opcode = static_cast<u16>(((op & 7) << 8) | m);
        cpu->fpu.ins_sel = cpu->regs.CS;
        cpu->fpu.ins_off = lin ? cpu->segd[SEG_CS].base + access.eip() : access.eip();
        if (!is_reg) {
            cpu->fpu.data_off = lin ? cpu->segd[seg].base + off : off;
            cpu->fpu.data_sel = seg == SEG_ES ? cpu->regs.ES : seg == SEG_CS ? cpu->regs.CS : seg == SEG_SS                                              ? cpu->regs.SS
                           : seg == SEG_DS                                              ? cpu->regs.DS : seg == SEG_FS                                              ? cpu->regs.FS : cpu->regs.GS;
        }
    };
    access.charge();
    // A store that faults leaves the status word as it was: the conversion's exceptions and
    // C1, and an empty ST(0)'s stack fault, become visible only once the store succeeds, as on
    // hardware.
    const auto store_keeping_status = [&](u16 before, auto &&store) {
        const u16 converted = cpu->fpu.sw;
        cpu->fpu.sw = before;
        store();
        cpu->fpu.sw = converted;
    };

    if (!is_reg) {
        switch (op) {
        case 0xD8: {
            const u32 bits = access.template read<u32>(
                seg, off);
            note_ptrs();
            if constexpr (FixedOpcode == 0xD8 && FixedRegister == 0 &&
                         FixedSubop == X87::OP_mul) {
                if (cpu->fpu.try_native_fp32_mul(bits)) return;
            }
            if constexpr (FixedOpcode == 0xD8 && FixedRegister == 0 &&
                         (FixedSubop == X87::OP_add || FixedSubop == X87::OP_sub)) {
                if (cpu->fpu.try_native_fp32_addsub(FixedSubop, bits)) return;
            }
            cpu->fpu_op_st0(rf, cpu->fpu.from_f32_note(bits));
            return;
        }
        case 0xDC: {
            const u64 bits = access.read64(seg, off);
            note_ptrs();
            cpu->fpu_op_st0(rf, cpu->fpu.from_f64_note(bits), true);
            return;
        }
        case 0xDA: {
            const i32 value = static_cast<i32>(
                access.template read<u32>(seg, off));
            note_ptrs();
            X87::core::value b = cpu->fpu.from_i32(value);
            cpu->fpu_op_st0(rf, b);
            return;
        }
        case 0xDE: {
            const i16 value = static_cast<i16>(
                access.template read<u16>(seg, off));
            note_ptrs();
            X87::core::value b = cpu->fpu.from_i32(value);
            cpu->fpu_op_st0(rf, b);
            return;
        }
        case 0xD9:
            switch (rf) {
            case 0: {
                const u32 bits = access.template read<u32>(
                    seg, off);
                note_ptrs();
                if constexpr (FixedOpcode == 0xD9 && FixedRegister == 0 && FixedSubop == 0) {
                    if (cpu->fpu.try_native_fp32_push(bits)) return;
                }
                cpu->fpu.load_push(cpu->fpu.from_f32_note(bits));
                return;
            }
            case 2: case 3: {
                note_ptrs();
                const u16 before = cpu->fpu.sw;
                u32 bits;
                if constexpr (FixedOpcode == 0xD9 && FixedRegister == 0 &&
                             (FixedSubop == 2 || FixedSubop == 3)) {
                    if (!cpu->fpu.try_native_fp32_store(bits)) {
                        X87::core::value v;
                        cpu->fpu.read(0, v);
                        bits = cpu->fpu.to_f32(v);
                    }
                } else {
                    X87::core::value v;
                    cpu->fpu.read(0, v);
                    bits = cpu->fpu.to_f32(v);
                }
                store_keeping_status(before, [&] {
                    access.template write<u32>(seg, off, bits);
                });
                if (rf == 3) cpu->fpu.pop();
                return;
            }
            case 4: cpu->fpu_env_load(access, seg, off, false); return;
            case 5: // FLDCW
                {
                const u16 cw = access.template read<u16>(
                    seg, off);
                note_ptrs();
                [[maybe_unused]] const u64 before =
                    cpu->native_x87_control_admission_class(cpu->native_state_mask);
                cpu->fpu.set_cw(cw);
                cpu->native_mask_refresh();
                if constexpr (hot_slow && !Access::direct)
                    if (before != cpu->native_x87_control_admission_class(cpu->native_state_mask))
                        cpu->virtual_end() = true;
                return;
                }
            case 6: cpu->fpu_env_store(access, seg, off, false); return;
            case 7:
                access.template write<u16>(
                    seg, off, cpu->fpu.cw);
                return; // FSTCW (the DD group's /7 is FSTSW)
            default: access.template fault<>(6);
            }
        case 0xDB:
            switch (rf) {
            case 0: {
                const i32 value = static_cast<i32>(
                    access.template read<u32>(seg, off));
                note_ptrs();
                // FILD is an exact conversion; x87 precision control rounds arithmetic, not loads.
                cpu->fpu.load_push(cpu->fpu.from_i32(value), true);
                return;
            }
            case 2: case 3: {
                note_ptrs();
                const u16 before = cpu->fpu.sw;
                X87::core::value v;
                cpu->fpu.read(0, v);
                const u32 value = static_cast<u32>(cpu->fpu.to_int(v, false, 32));
                store_keeping_status(before, [&] {
                    access.template write<u32>(seg, off, value);
                });
                if (rf == 3) cpu->fpu.pop();
                return;
            }
            case 5: {
                const floatx80 value = access.read80(seg, off);
                note_ptrs();
                cpu->fpu.load_push(cpu->fpu.from_x80(value));
                return;
            }
            case 7: {
                note_ptrs();
                const u16 before = cpu->fpu.sw;
                X87::core::value v;
                cpu->fpu.read(0, v);
                store_keeping_status(before, [&] { access.write80(seg, off, v); });
                cpu->fpu.pop();
                return;
            }
            default: access.template fault<>(6);
            }
        case 0xDD:
            switch (rf) {
            case 0: {
                const u64 bits = access.read64(seg, off);
                note_ptrs();
                cpu->fpu.load_push(cpu->fpu.from_f64_note(bits), true);
                return;
            }
            case 2: case 3: {
                note_ptrs();
                const u16 before = cpu->fpu.sw;
                X87::core::value v;
                cpu->fpu.read(0, v);
                const u64 bits = cpu->fpu.to_f64(v);
                store_keeping_status(before, [&] { access.write64(seg, off, bits); });
                if (rf == 3) cpu->fpu.pop();
                return;
            }
            case 4: cpu->fpu_env_load(access, seg, off, true); return;
            case 6: cpu->fpu_env_store(access, seg, off, true); return;
            case 7:
                access.template write<u16>(
                    seg, off, cpu->fpu.status());
                return;
            default: access.template fault<>(6);
            }
        case 0xDF:
            switch (rf) {
            case 0: {
                const i16 value = static_cast<i16>(
                    access.template read<u16>(seg, off));
                note_ptrs();
                cpu->fpu.load_push(cpu->fpu.from_i32(value));
                return;
            }
            case 2: case 3: {
                note_ptrs();
                const u16 before = cpu->fpu.sw;
                X87::core::value v;
                cpu->fpu.read(0, v);
                const u16 value = static_cast<u16>(cpu->fpu.to_int(v, false, 16));
                store_keeping_status(before, [&] {
                    access.template write<u16>(seg, off, value);
                });
                if (rf == 3) cpu->fpu.pop();
                return;
            }
            case 4:
                cpu->fpu_bcd_load(access, seg, off);
                note_ptrs();
                return;
            case 5: {
                const i64 value = static_cast<i64>(access.read64(seg, off));
                note_ptrs();
                // Every signed 64-bit integer is exactly representable by the architectural
                // 64-bit x87 significand.
                cpu->fpu.load_push(cpu->fpu.from_i64(value), true);
                return;
            }
            case 6:
                note_ptrs();
                cpu->fpu_bcd_store(access, seg, off);
                return;
            case 7: {
                note_ptrs();
                const u16 before = cpu->fpu.sw;
                X87::core::value v;
                cpu->fpu.read(0, v);
                const u64 value = static_cast<u64>(cpu->fpu.to_int64(v, false));
                store_keeping_status(before, [&] { access.write64(seg, off, value); });
                cpu->fpu.pop();
                return;
            }
            default: access.template fault<>(6);
            }
        default: access.template fault<>(6);
        }
    }

    u32 i = m & 7;
    switch (op) {
    case 0xD8: {
        note_ptrs();
        X87::core::value b;
        cpu->fpu.read(i, b);
        cpu->fpu_op_st0(rf, b);
        return;
    }
    case 0xDC:
        note_ptrs();
        if (rf == X87::OP_cmp || rf == X87::OP_cmpp) { // no reversed form: these compare ST(0) with ST(i)
            X87::core::value b;
            cpu->fpu.read(i, b);
            cpu->fpu_op_st0(rf, b);
            return;
        }
        cpu->fpu_op_sti(rf, i, false);
        return;
    case 0xDE:
        note_ptrs();
        if (m == 0xD9) { // FCOMPP
            X87::core::value a, b;
            cpu->fpu.read(0, a);
            cpu->fpu.read(1, b);
            cpu->fpu.compare(a, b, false);
            cpu->fpu.pop();
            cpu->fpu.pop();
            return;
        }
        cpu->fpu_op_sti(rf, i, true);
        return;
    case 0xD9:
        if (rf == 0) { // FLD ST(i): read before the push, the source index shifts with TOP
            note_ptrs();
            X87::core::value v;
            const bool wide = cpu->fpu.native_bank_wide((cpu->fpu.top + i) & 7);
            cpu->fpu.read(i, v);
            cpu->fpu.load_push(v, wide);
            return;
        }
        if (rf == 1) { note_ptrs(); cpu->fpu.exchange_checked(i); return; } // FXCH
        switch (m) {
        case 0xD0: note_ptrs(); return; // FNOP
        case 0xE0: {
            note_ptrs();
            cpu->fpu.clear_c1();
            X87::core::value v;
            const bool wide = cpu->fpu.native_bank_wide(cpu->fpu.top);
            if (cpu->fpu.read(0, v)) cpu->fpu.set(0, cpu->fpu.negate(v), wide);
            return;
        }
        case 0xE1: {
            note_ptrs();
            cpu->fpu.clear_c1();
            X87::core::value v;
            const bool wide = cpu->fpu.native_bank_wide(cpu->fpu.top);
            if (cpu->fpu.read(0, v)) cpu->fpu.set(0, cpu->fpu.absolute(v), wide);
            return;
        }
        case 0xE4: { note_ptrs(); X87::core::value v; cpu->fpu.read(0, v); cpu->fpu.compare(v, cpu->fpu.zero_value(false), false); return; }
        case 0xE5: note_ptrs(); cpu->fpu.fxam(); return;
        case 0xE8: case 0xE9: case 0xEA: case 0xEB: case 0xEC: case 0xED: case 0xEE:
            note_ptrs();
            cpu->fpu.apply_control();
            cpu->fpu.load_push(cpu->fpu.constant(m - 0xE8));
            return;
        case 0xF0: note_ptrs(); cpu->fpu.f2xm1(); return;
        case 0xF1: note_ptrs(); cpu->fpu.fyl2x(false); return;
        case 0xF2: note_ptrs(); cpu->fpu.fptan(); return;
        case 0xF3: note_ptrs(); cpu->fpu.fpatan(); return;
        case 0xF4: note_ptrs(); cpu->fpu.fxtract(); return;
        case 0xF5: case 0xF8: { // FPREM1 / FPREM
            note_ptrs();
            X87::core::value a, b;
            cpu->fpu.read(0, a);
            cpu->fpu.read(1, b);
            cpu->fpu.set(0, cpu->fpu.prem(a, b, m == 0xF5));
            return;
        }
        case 0xF6: note_ptrs(); cpu->fpu.clear_c1(); cpu->fpu.top = static_cast<u8>((cpu->fpu.top - 1) & 7); return; // FDECSTP
        case 0xF7: note_ptrs(); cpu->fpu.clear_c1(); cpu->fpu.top = static_cast<u8>((cpu->fpu.top + 1) & 7); return; // FINCSTP
        case 0xF9: note_ptrs(); cpu->fpu.fyl2x(true); return;
        case 0xFA: { note_ptrs(); X87::core::value v; cpu->fpu.read(0, v); cpu->fpu.set(0, cpu->fpu.sqrt(v)); return; }
        case 0xFB: note_ptrs(); cpu->fpu.fsincos(); return;
        case 0xFC: { note_ptrs(); X87::core::value v; cpu->fpu.read(0, v); cpu->fpu.set_rounded_integer(0, cpu->fpu.round_int(v)); return; }
        case 0xFD: { // FSCALE
            note_ptrs();
            X87::core::value a, b;
            cpu->fpu.read(0, a);
            cpu->fpu.read(1, b);
            cpu->fpu.set(0, cpu->fpu.scale(a, b));
            return;
        }
        case 0xFE: note_ptrs(); cpu->fpu.fsin(); return;
        case 0xFF: note_ptrs(); cpu->fpu.fcos(); return;
        default: access.template fault<>(6);
        }
    case 0xDA:
        if constexpr (traits::isa686) {
            if (m >= 0xC0 && m <= 0xDF) { // FCMOVB/E/BE/U ST(0),ST(i)
                note_ptrs();
                const u32 condition = (m >> 3) & 3;
                const bool take = condition == 0 ? cpu->regs.F.CF
                                : condition == 1             ? cpu->regs.F.ZF
                                : condition == 2             ? (cpu->regs.F.CF || cpu->regs.F.ZF)
                                                 : cpu->regs.F.get_PF();
                if (take) {
                    X87::core::value destination, source;
                    const bool destination_valid = cpu->fpu.read(0, destination);
                    const bool source_valid = cpu->fpu.read(i, source);
                    if (destination_valid && source_valid) cpu->fpu.copy(0, i);
                    else if (cpu->fpu.cw & 1) cpu->fpu.set(0, cpu->fpu.indefinite_value());
                }
                return;
            }
        }
        if (m == 0xE9) { // FUCOMPP
            note_ptrs();
            X87::core::value a, b;
            cpu->fpu.read(0, a);
            cpu->fpu.read(1, b);
            cpu->fpu.compare(a, b, true);
            cpu->fpu.pop();
            cpu->fpu.pop();
            return;
        }
        access.template fault<>(6);
    case 0xDB:
        if constexpr (traits::isa686) {
            if (m >= 0xC0 && m <= 0xDF) { // FCMOVNB/NE/NBE/NU ST(0),ST(i)
                note_ptrs();
                const u32 condition = (m >> 3) & 3;
                const bool take = condition == 0 ? !cpu->regs.F.CF
                                : condition == 1             ? !cpu->regs.F.ZF
                                : condition == 2             ? !(cpu->regs.F.CF || cpu->regs.F.ZF)
                                                 : !cpu->regs.F.get_PF();
                if (take) {
                    X87::core::value destination, source;
                    const bool destination_valid = cpu->fpu.read(0, destination);
                    const bool source_valid = cpu->fpu.read(i, source);
                    if (destination_valid && source_valid) cpu->fpu.copy(0, i);
                    else if (cpu->fpu.cw & 1) cpu->fpu.set(0, cpu->fpu.indefinite_value());
                }
                return;
            }
            if (m >= 0xE8 && m <= 0xF7) { // FUCOMI / FCOMI ST(0),ST(i)
                note_ptrs();
                X87::core::value a, b;
                const u16 before_sw = cpu->fpu.sw;
                constexpr u16 result_cc = X87::SW_C0 | X87::SW_C2 | X87::SW_C3;
                const u16 preserved_cc = before_sw & result_cc;
                cpu->fpu.read(0, a);
                cpu->fpu.read(i, b);
                cpu->fpu.compare(a, b, m < 0xF0);
                const u16 compare_sw = cpu->fpu.sw;
                cpu->fpu.sw = static_cast<u16>((cpu->fpu.sw & ~result_cc) | preserved_cc);
                const bool newly_unmasked = !(before_sw & X87::SW_ES) && cpu->fpu.pending();
                if (!newly_unmasked || (cpu->fpu.cw & 1)) {
                    cpu->regs.F.CF = (compare_sw & X87::SW_C0) != 0;
                    cpu->regs.F.PF = (compare_sw & X87::SW_C2) ? 0 : 1;
                    cpu->regs.F.ZF = (compare_sw & X87::SW_C3) != 0;
                }
                // OF/SF/AF are cleared even when an unmasked invalid operation suppresses
                // publication of CF/PF/ZF.
                cpu->regs.F.OF = cpu->regs.F.SF = cpu->regs.F.AF = 0;
                return;
            }
        }
        switch (m) {
        case 0xE0: case 0xE1: note_ptrs(); return; // FNENI/FNDISI: 8087 interrupt control, ignored
        case 0xE2: note_ptrs(); cpu->fpu.sw &= 0x7F00; return; // FNCLEX: exceptions + ES + B, condition codes kept
        case 0xE3: // FNINIT
            note_ptrs();
            cpu->fpu.init();
            cpu->native_mask_refresh(); // CW resets to 0x037F: RC nearest, masked, PC=64
            return;
        case 0xE4: note_ptrs(); return; // FSETPM: a 387 needs no mode switch
        default: access.template fault<>(6);
        }
    case 0xDD:
        switch (rf) {
        case 0: note_ptrs(); cpu->fpu.release(i); return; // FFREE
        case 2: case 3: { // FST/FSTP ST(i)
            note_ptrs();
            cpu->fpu.clear_c1();
            X87::core::value v;
            const bool wide = cpu->fpu.native_bank_wide(cpu->fpu.top);
            cpu->fpu.read(0, v);
            cpu->fpu.set(i, v, wide);
            if (rf == 3) cpu->fpu.pop();
            return;
        }
        case 4: case 5: { // FUCOM/FUCOMP
            note_ptrs();
            X87::core::value a, b;
            cpu->fpu.read(0, a);
            cpu->fpu.read(i, b);
            cpu->fpu.compare(a, b, true);
            if (rf == 5) cpu->fpu.pop();
            return;
        }
        default: access.template fault<>(6);
        }
    case 0xDF:
        if constexpr (traits::isa686) {
            if (m >= 0xE8 && m <= 0xF7) { // FUCOMIP / FCOMIP ST(0),ST(i)
                note_ptrs();
                X87::core::value a, b;
                const u16 before_sw = cpu->fpu.sw;
                constexpr u16 result_cc = X87::SW_C0 | X87::SW_C2 | X87::SW_C3;
                const u16 preserved_cc = before_sw & result_cc;
                cpu->fpu.read(0, a);
                cpu->fpu.read(i, b);
                cpu->fpu.compare(a, b, m < 0xF0);
                const u16 compare_sw = cpu->fpu.sw;
                cpu->fpu.sw = static_cast<u16>((cpu->fpu.sw & ~result_cc) | preserved_cc);
                const bool newly_unmasked = !(before_sw & X87::SW_ES) && cpu->fpu.pending();
                if (!newly_unmasked || (cpu->fpu.cw & 1)) {
                    cpu->regs.F.CF = (compare_sw & X87::SW_C0) != 0;
                    cpu->regs.F.PF = (compare_sw & X87::SW_C2) ? 0 : 1;
                    cpu->regs.F.ZF = (compare_sw & X87::SW_C3) != 0;
                    cpu->fpu.pop();
                }
                cpu->regs.F.OF = cpu->regs.F.SF = cpu->regs.F.AF = 0;
                return;
            }
        }
        if (m == 0xE0) { note_ptrs(); cpu->regs.AX = cpu->fpu.status(); return; } // FNSTSW AX
        access.template fault<>(6);
    default: access.template fault<>(6);
    }
}

template<variants V>
void core<V>::esc_387(core *cpu) {
    [[clang::always_inline]] esc_387_impl(cpu);
}

template<variants V>
void core<V>::native_x87_exact(decoded_cell &cell, u32 prefix, u32 guest_eip, u64 operand,
                               u32 bytes) {
    if constexpr (!traits::isa386) {
        std::abort();
    } else {
        prepare_direct_ci_exception(cell);
        regs.EIP = guest_eip;
        start_regs.EIP = guest_eip;
        d.start_IP = guest_eip;
        native_settle_prefix = prefix;
        const bool virtual_end_before = virtual_end();
        const bool host_mmu = cached_chain_host_mmu;
        if (cell.prefix_cycles & (decoded_cell_checked_memory | decoded_cell_checked_write))
            cached_chain_host_mmu = false;
        x87_replay_access access{this, &cell, guest_eip, operand, bytes};
        access.operand_offset = access.offset();
        const bool was_narrow = fpu.native_wide_mask == 0;
        if (cell.ea.is_reg) esc_387_body<-1, 1, -1>(this, access);
        else esc_387_body<-1, 0, -1>(this, access);
        if (was_narrow != (fpu.native_wide_mask == 0)) native_mask_refresh();
        cached_chain_host_mmu = host_mmu;
        executing_cell = nullptr;
        virtual_end() = virtual_end() || virtual_end_before;
    }
}
