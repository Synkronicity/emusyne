// x86.cpp, inside namespace X86 and PC_LOCKSTEP_DIAG. The native-vs-interpreter lockstep: its
// snapshots, the bus wrappers that capture the native block, and the interpreter replay and compare.

template<variants V>
fault_jmp_context &core<V>::active_fault_context() {
    if (native_lockstep && native_lockstep->replaying) return native_lockstep_fault_jmp;
    // Para's own fault paths (a raw device access the CI re-runs) keep consuming the check's log.
    if (para_check && para_check->interpreting) return para_check_fault_jmp;
    // A fault/boundary escape bypasses native_chain's normal verifier epilogue. Remove the
    // primary-side FIFO wrappers before returning to the scheduler; otherwise the next block's
    // source snapshot saves a wrapper as its "raw" bus and recursively calls itself.
    if (native_lockstep && bus_ptr == this) native_lockstep_abandon_primary();
    return fault_jmp;
}

template<variants V>
void core<V>::native_lockstep_save(native_lockstep_snapshot &s) {
    s.regs = regs;
    memcpy(s.segd, segd, sizeof segd);
    s.decode = d;
    s.start_regs = start_regs;
    memcpy(s.fpu_st, fpu.st, sizeof fpu.st);
    memcpy(s.fpu_st_d, fpu.st_d, sizeof fpu.st_d);
    memcpy(s.fpu_st_f, fpu.st_f, sizeof fpu.st_f);
    s.fpu_native_wide_mask = fpu.native_wide_mask;
    memcpy(s.fpu_tag, fpu.tag, sizeof fpu.tag);
    memcpy(s.fpu_mmx, fpu.mmx, sizeof fpu.mmx);
    s.fpu_mmx_raw_mask = fpu.mmx_raw_mask;
    memcpy(s.xmm, xmm, sizeof xmm);
    s.mxcsr = mxcsr;
    s.fpu_cw = fpu.cw; s.fpu_sw = fpu.sw; s.fpu_top = fpu.top;
    s.fpu_opcode = fpu.opcode; s.fpu_ins_off = fpu.ins_off; s.fpu_data_off = fpu.data_off;
    s.fpu_ins_sel = fpu.ins_sel; s.fpu_data_sel = fpu.data_sel;
    s.fpu_host = fpu.host_fpu_enabled; s.fpu_mode = fpu.mode;
    s.fpu_precision = fpu.native_precision;
    s.cycles = cpu_clock(); s.native_state_mask = native_state_mask; s.tsc_offset = tsc_offset;
    s.timestamp_rate_denominator = timestamp_rate_denominator;
    s.timestamp_epoch_cycles = timestamp_epoch_cycles;
    s.timestamp_epoch_value = timestamp_epoch_value;
    s.msr_sysenter_cs = msr_sysenter_cs; s.msr_sysenter_esp = msr_sysenter_esp;
    s.msr_sysenter_eip = msr_sysenter_eip;
    s.mtrr = mtrr; s.pat = pat; s.apic_base = apic_base; s.p6_poweron = p6_poweron;
    s.p6_l2 = p6_l2;
    s.mapping_epoch = mapping_epoch; s.native_top_adjust = native_top_adjust;
    s.halted = halted; s.shutdown = shutdown; s.interrupt_inhibit = interrupt_inhibit;
    s.rf_pending_clear = rf_pending_clear; s.last_exception_type = last_exception_type;
}

template<variants V>
void core<V>::native_lockstep_load(const native_lockstep_snapshot &s) {
    end_ci_clock(); // snapshot restoration replaces the execution epoch
    regs = s.regs;
    memcpy(segd, s.segd, sizeof segd);
    d = s.decode;
    start_regs = s.start_regs;
    memcpy(fpu.st, s.fpu_st, sizeof fpu.st);
    memcpy(fpu.st_d, s.fpu_st_d, sizeof fpu.st_d);
    memcpy(fpu.st_f, s.fpu_st_f, sizeof fpu.st_f);
    fpu.native_wide_mask = s.fpu_native_wide_mask;
    memcpy(fpu.tag, s.fpu_tag, sizeof fpu.tag);
    memcpy(fpu.mmx, s.fpu_mmx, sizeof fpu.mmx);
    fpu.mmx_raw_mask = s.fpu_mmx_raw_mask;
    memcpy(xmm, s.xmm, sizeof xmm);
    mxcsr = s.mxcsr;
    fpu.cw = s.fpu_cw; fpu.sw = s.fpu_sw; fpu.top = s.fpu_top;
    fpu.opcode = s.fpu_opcode; fpu.ins_off = s.fpu_ins_off; fpu.data_off = s.fpu_data_off;
    fpu.ins_sel = s.fpu_ins_sel; fpu.data_sel = s.fpu_data_sel;
    fpu.host_fpu_enabled = s.fpu_host; fpu.mode = s.fpu_mode;
    fpu.native_precision = s.fpu_precision;
    cycles = s.cycles; native_state_mask = s.native_state_mask; tsc_offset = s.tsc_offset;
    timestamp_rate_denominator = s.timestamp_rate_denominator;
    timestamp_epoch_cycles = s.timestamp_epoch_cycles;
    timestamp_epoch_value = s.timestamp_epoch_value;
    msr_sysenter_cs = s.msr_sysenter_cs; msr_sysenter_esp = s.msr_sysenter_esp;
    msr_sysenter_eip = s.msr_sysenter_eip;
    mtrr = s.mtrr; pat = s.pat; apic_base = s.apic_base; p6_poweron = s.p6_poweron;
    p6_l2 = s.p6_l2;
    mapping_epoch = s.mapping_epoch; native_top_adjust = s.native_top_adjust;
    wait_parked = 0; wait_cycle_from = 0; halted = s.halted; shutdown = s.shutdown; interrupt_inhibit = s.interrupt_inhibit;
    rf_pending_clear = s.rf_pending_clear; last_exception_type = s.last_exception_type;
    invalidate_stack_cache();
    invalidate_fetch_a_cache();
    fpu.apply_host_control();
}

template<variants V>
[[noreturn]] void core<V>::native_lockstep_abort_access_compare() {
    native_lockstep->access_mismatch = true;
    native_lockstep->failures++;
    X86_FAULT_LONGJMP(native_lockstep_fault_jmp);
}

template<variants V>
u8 core<V>::native_ls_read8(void *p, u32 a) {
    auto *c = static_cast<core *>(p); auto &ls = *c->native_lockstep;
    if (ls.replaying) {
        if (ls.reads.empty()) { fprintf(stderr, "[x86-native-lockstep] READ8 underrun %08x\n", a); c->native_lockstep_abort_access_compare(); }
        auto r = ls.reads.front(); ls.reads.pop_front();
        if (r.address != a || r.size != 1) { fprintf(stderr, "[x86-native-lockstep] READ8 mismatch got=%08x/%u want=%08x/1 primary-before=%u shadow-before=%u\n", r.address, r.size, a, r.retired_before, c->native_lockstep_retired_hint); c->native_lockstep_abort_access_compare(); }
        return static_cast<u8>(r.value);
    }
    const u8 v = ls.read8(ls.raw_bus_ptr, a);
    ls.reads.push_back({a, v, c->native_lockstep_retired_hint, 1});
    return v;
}

template<variants V>
u16 core<V>::native_ls_read16(void *p, u32 a) {
    auto *c = static_cast<core *>(p); auto &ls = *c->native_lockstep;
    const bool ram = a < ls.fast_ram_limit && 2 <= ls.fast_ram_limit - a &&
                     !(a < 0x100000u && a + 2 > 0xA0000u);
    if (ls.replaying) {
        if (ram) {
            u16 v = 0;
            for (u32 n = 0; n < 2; n++) {
                if (ls.reads.empty()) {
                    fprintf(stderr, "[x86-native-lockstep] READ16 underrun %08x+%u\n", a, n);
                    c->native_lockstep_abort_access_compare();
                }
                auto r = ls.reads.front(); ls.reads.pop_front();
                if (r.address != a + n || r.size != 1) {
                    fprintf(stderr,
                            "[x86-native-lockstep] READ16 byte mismatch got=%08x/%u want=%08x/1\n",
                            r.address, r.size, a + n);
                    c->native_lockstep_abort_access_compare();
                }
                v |= static_cast<u16>(static_cast<u8>(r.value)) << (n * 8);
            }
            return v;
        }
        if (ls.reads.empty()) { fprintf(stderr, "[x86-native-lockstep] READ16 underrun %08x\n", a); c->native_lockstep_abort_access_compare(); }
        auto r = ls.reads.front(); ls.reads.pop_front();
        if (r.address != a || r.size != 2) { fprintf(stderr, "[x86-native-lockstep] READ16 mismatch got=%08x/%u want=%08x/2\n", r.address, r.size, a); c->native_lockstep_abort_access_compare(); }
        return static_cast<u16>(r.value);
    }
    u16 v;
    if (ls.read16) v = ls.read16(ls.raw_bus_ptr, a);
    else {
        const u8 lo = ls.read8(ls.raw_bus_ptr, a);
        const u8 hi = ls.read8(ls.raw_bus_ptr, a + 1);
        v = static_cast<u16>(lo | (static_cast<u16>(hi) << 8));
    }
    const u32 retired = c->native_lockstep_retired_hint;
    if (ram) {
        ls.reads.push_back({a, static_cast<u8>(v), retired, 1});
        ls.reads.push_back({a + 1, static_cast<u8>(v >> 8), retired, 1});
    } else ls.reads.push_back({a, v, retired, 2});
    return v;
}

template<variants V>
u32 core<V>::native_ls_read32(void *p, u32 a) {
    auto *c = static_cast<core *>(p); auto &ls = *c->native_lockstep;
    const bool ram = a < ls.fast_ram_limit && 4 <= ls.fast_ram_limit - a &&
                     !(a < 0x100000u && a + 4 > 0xA0000u);
    if (ls.replaying) {
        if (ram) {
            u32 v = 0;
            for (u32 n = 0; n < 4; n++) {
                if (ls.reads.empty()) {
                    fprintf(stderr, "[x86-native-lockstep] READ32 underrun %08x+%u\n", a, n);
                    c->native_lockstep_abort_access_compare();
                }
                auto r = ls.reads.front(); ls.reads.pop_front();
                if (r.address != a + n || r.size != 1) {
                    fprintf(stderr,
                            "[x86-native-lockstep] READ32 byte mismatch got=%08x/%u want=%08x/1 "
                            "primary-before=%u shadow-before=%u\n",
                            r.address, r.size, a + n, r.retired_before,
                            c->native_lockstep_retired_hint);
                    c->native_lockstep_abort_access_compare();
                }
                v |= static_cast<u32>(static_cast<u8>(r.value)) << (n * 8);
            }
            return v;
        }
        if (ls.reads.empty()) { fprintf(stderr, "[x86-native-lockstep] READ32 underrun %08x\n", a); c->native_lockstep_abort_access_compare(); }
        auto r = ls.reads.front(); ls.reads.pop_front();
        if (r.address != a || r.size != 4) { fprintf(stderr, "[x86-native-lockstep] READ32 mismatch got=%08x/%u want=%08x/4\n", r.address, r.size, a); c->native_lockstep_abort_access_compare(); }
        return r.value;
    }
    u32 v;
    if (ls.read32) v = ls.read32(ls.raw_bus_ptr, a);
    else if (ls.read16) {
        const u16 lo = ls.read16(ls.raw_bus_ptr, a);
        const u16 hi = ls.read16(ls.raw_bus_ptr, a + 2);
        v = lo | (static_cast<u32>(hi) << 16);
    } else {
        const u8 b0 = ls.read8(ls.raw_bus_ptr, a);
        const u8 b1 = ls.read8(ls.raw_bus_ptr, a + 1);
        const u8 b2 = ls.read8(ls.raw_bus_ptr, a + 2);
        const u8 b3 = ls.read8(ls.raw_bus_ptr, a + 3);
        v = b0 | (static_cast<u32>(b1) << 8) | (static_cast<u32>(b2) << 16) |
            (static_cast<u32>(b3) << 24);
    }
    const u32 retired = c->native_lockstep_retired_hint;
    if (ram) {
        for (u32 n = 0; n < 4; n++)
            ls.reads.push_back({a + n, static_cast<u8>(v >> (n * 8)), retired, 1});
    } else ls.reads.push_back({a, v, retired, 4});
    return v;
}

template<variants V>
void core<V>::native_ls_write8(void *p, u32 a, u8 v) {
    auto *c = static_cast<core *>(p); auto &ls = *c->native_lockstep;
    if (ls.replaying) {
        if (ls.writes.empty()) { fprintf(stderr, "[x86-native-lockstep] WRITE8 underrun %08x=%02x\n", a, v); c->native_lockstep_abort_access_compare(); }
        auto r = ls.writes.front(); ls.writes.pop_front();
        if (r.address != a || r.size != 1 || u8(r.value) != v) { fprintf(stderr, "[x86-native-lockstep] WRITE8 mismatch %08x=%02x primary=%08x=%02x\n", a, v, r.address, u8(r.value)); c->native_lockstep_abort_access_compare(); }
        return;
    }
    ls.writes.push_back({a, v, c->native_lockstep_retired_hint, 1});
    ls.write8(ls.raw_bus_ptr, a, v);
}

template<variants V>
void core<V>::native_ls_write16(void *p, u32 a, u16 v) {
    auto *c = static_cast<core *>(p); auto &ls = *c->native_lockstep;
    const bool ram = a < ls.fast_ram_limit && 2 <= ls.fast_ram_limit - a &&
                     !(a < 0x100000u && a + 2 > 0xA0000u);
    if (ls.replaying) {
        if (ram) {
            for (u32 n = 0; n < 2; n++) {
                if (ls.writes.empty()) {
                    fprintf(stderr, "[x86-native-lockstep] WRITE16 underrun %08x+%u\n", a, n);
                    c->native_lockstep_abort_access_compare();
                }
                auto r = ls.writes.front(); ls.writes.pop_front();
                const u8 want = static_cast<u8>(v >> (n * 8));
                if (r.address != a + n || r.size != 1 || static_cast<u8>(r.value) != want) {
                    fprintf(stderr,
                            "[x86-native-lockstep] WRITE16 byte mismatch %08x=%02x primary=%08x/%u=%02x\n",
                            a + n, want, r.address, r.size, static_cast<u8>(r.value));
                    c->native_lockstep_abort_access_compare();
                }
            }
            return;
        }
        if (ls.writes.empty()) { fprintf(stderr, "[x86-native-lockstep] WRITE16 underrun %08x=%04x\n", a, v); c->native_lockstep_abort_access_compare(); }
        auto r = ls.writes.front(); ls.writes.pop_front();
        if (r.address != a || r.size != 2 || u16(r.value) != v) { fprintf(stderr, "[x86-native-lockstep] WRITE16 mismatch %08x=%04x primary=%08x=%04x\n", a, v, r.address, u16(r.value)); c->native_lockstep_abort_access_compare(); }
        return;
    }
    const u32 retired = c->native_lockstep_retired_hint;
    if (ram) {
        ls.writes.push_back({a, static_cast<u8>(v), retired, 1});
        ls.writes.push_back({a + 1, static_cast<u8>(v >> 8), retired, 1});
    } else ls.writes.push_back({a, v, retired, 2});
    if (ls.write16) ls.write16(ls.raw_bus_ptr, a, v);
    else { ls.write8(ls.raw_bus_ptr, a, u8(v)); ls.write8(ls.raw_bus_ptr, a + 1, u8(v >> 8)); }
}

template<variants V>
void core<V>::native_ls_write32(void *p, u32 a, u32 v) {
    auto *c = static_cast<core *>(p); auto &ls = *c->native_lockstep;
    const bool ram = a < ls.fast_ram_limit && 4 <= ls.fast_ram_limit - a &&
                     !(a < 0x100000u && a + 4 > 0xA0000u);
    if (ls.replaying) {
        if (ram) {
            for (u32 n = 0; n < 4; n++) {
                if (ls.writes.empty()) {
                    fprintf(stderr, "[x86-native-lockstep] WRITE32 underrun %08x+%u\n", a, n);
                    c->native_lockstep_abort_access_compare();
                }
                auto r = ls.writes.front(); ls.writes.pop_front();
                const u8 want = static_cast<u8>(v >> (n * 8));
                if (r.address != a + n || r.size != 1 || static_cast<u8>(r.value) != want) {
                    fprintf(stderr,
                            "[x86-native-lockstep] WRITE32 byte mismatch %08x=%02x primary=%08x/%u=%02x\n",
                            a + n, want, r.address, r.size, static_cast<u8>(r.value));
                    c->native_lockstep_abort_access_compare();
                }
            }
            return;
        }
        if (ls.writes.empty()) { fprintf(stderr, "[x86-native-lockstep] WRITE32 underrun %08x=%08x\n", a, v); c->native_lockstep_abort_access_compare(); }
        auto r = ls.writes.front(); ls.writes.pop_front();
        if (r.address != a || r.size != 4 || r.value != v) { fprintf(stderr, "[x86-native-lockstep] WRITE32 mismatch %08x=%08x primary=%08x=%08x\n", a, v, r.address, r.value); c->native_lockstep_abort_access_compare(); }
        return;
    }
    const u32 retired = c->native_lockstep_retired_hint;
    if (ram) {
        for (u32 n = 0; n < 4; n++)
            ls.writes.push_back({a + n, static_cast<u8>(v >> (n * 8)), retired, 1});
    } else ls.writes.push_back({a, v, retired, 4});
    if (ls.write32) ls.write32(ls.raw_bus_ptr, a, v);
    else if (ls.write16) { ls.write16(ls.raw_bus_ptr, a, u16(v)); ls.write16(ls.raw_bus_ptr, a + 2, u16(v >> 16)); }
    else for (u32 n = 0; n < 4; n++) ls.write8(ls.raw_bus_ptr, a + n, u8(v >> (n * 8)));
}

#define X86_LS_IO_READ(bits, type) \
template<variants V> type core<V>::native_ls_in##bits(void *p, u16 a) { \
    auto *c = static_cast<core *>(p); auto &ls = *c->native_lockstep; \
    if (ls.replaying) { \
        if (ls.reads.empty()) { fprintf(stderr, "[x86-native-lockstep] IN underrun %04x\n", a); ls.failures++; return 0; } \
        auto r = ls.reads.front(); ls.reads.pop_front(); \
        if (r.address != (0x10000u | a) || r.size != sizeof(type)) ls.failures++; \
        return static_cast<type>(r.value); \
    } \
    type v = ls.in##bits ? ls.in##bits(ls.raw_bus_ptr, a) : 0; \
    ls.reads.push_back({0x10000u | a, static_cast<u32>(v), \
                        c->native_lockstep_retired_hint, sizeof(type)}); return v; \
}
X86_LS_IO_READ(8, u8)
X86_LS_IO_READ(16, u16)
X86_LS_IO_READ(32, u32)
#undef X86_LS_IO_READ

#define X86_LS_IO_WRITE(bits, type) \
template<variants V> void core<V>::native_ls_out##bits(void *p, u16 a, type v) { \
    auto *c = static_cast<core *>(p); auto &ls = *c->native_lockstep; \
    if (ls.replaying) { \
        if (ls.writes.empty()) { fprintf(stderr, "[x86-native-lockstep] OUT underrun %04x\n", a); ls.failures++; return; } \
        auto r = ls.writes.front(); ls.writes.pop_front(); \
        if (r.address != (0x10000u | a) || r.size != sizeof(type) || r.value != static_cast<u32>(v)) ls.failures++; \
        return; \
    } \
    ls.writes.push_back({0x10000u | a, static_cast<u32>(v), \
                         c->native_lockstep_retired_hint, sizeof(type)}); \
    if (ls.out##bits) ls.out##bits(ls.raw_bus_ptr, a, v); \
}
X86_LS_IO_WRITE(8, u8)
X86_LS_IO_WRITE(16, u16)
X86_LS_IO_WRITE(32, u32)
#undef X86_LS_IO_WRITE

template<variants V>
u8 core<V>::native_lockstep_fetch(u32 linear) {
    auto &ls = *native_lockstep;
    if (ls.replaying && linear - ls.code_linear < ls.code.size())
        return ls.code[linear - ls.code_linear];
    u32 physical = linear;
    if constexpr (traits::isa386) {
        if (regs.CR0 & 0x80000000u) {
            const auto raw32 = [&](u32 a) {
                if (ls.read32) return ls.read32(ls.raw_bus_ptr, a);
                if (ls.read16)
                    return u32(ls.read16(ls.raw_bus_ptr, a)) |
                           (u32(ls.read16(ls.raw_bus_ptr, a + 2)) << 16);
                return u32(ls.read8(ls.raw_bus_ptr, a)) |
                       (u32(ls.read8(ls.raw_bus_ptr, a + 1)) << 8) |
                       (u32(ls.read8(ls.raw_bus_ptr, a + 2)) << 16) |
                       (u32(ls.read8(ls.raw_bus_ptr, a + 3)) << 24);
            };
            const u32 pde = raw32((regs.CR3 & 0xFFFFF000u) + ((linear >> 22) << 2));
            if ((pde & 1) && large_page(pde)) {
                if (!large_page_reserved(pde)) physical = large_page_base(linear, pde) | (linear & 0xfff);
            } else if (pde & 1) {
                const u32 pte = raw32((pde & 0xFFFFF000u) + (((linear >> 12) & 0x3FFu) << 2));
                if (pte & 1) physical = (pte & 0xFFFFF000u) | (linear & 0xFFFu);
            }
        }
    }
    return ls.read8(ls.raw_bus_ptr, physical); // instruction fetch is not a data-FIFO access
}

template<variants V>
u8 core<V>::native_lockstep_page_read8(u32 physical) {
    auto &ls = *native_lockstep;
    if (ls.replaying) {
        // Raw-window and shadow-DTLB hits need not walk at the same instruction. Page-table reads
        // are therefore history samples, not an architectural FIFO. If no remaining guest write
        // can change this byte, final live memory is also its current value (A/D walker writes do
        // not change translation/permission bits). Otherwise select a primary sample from before
        // that next write; never let the shadow observe future guest page-table state.
        u32 next_write = UINT32_MAX;
        for (const auto &w : ls.writes) {
            if (w.retired_before < native_lockstep_retired_hint) continue;
            if (w.address <= physical && physical < u64(w.address) + w.size)
                next_write = std::min(next_write, w.retired_before);
        }
        if (next_write == UINT32_MAX)
            return ls.read8(ls.raw_bus_ptr, physical);
        const native_lockstep_access *best = nullptr;
        for (const auto &r : ls.page_reads) {
            if (r.address != physical || r.size != 1 || r.retired_before >= next_write) continue;
            if (r.retired_before <= native_lockstep_retired_hint) {
                if (!best || best->retired_before > native_lockstep_retired_hint ||
                    r.retired_before > best->retired_before) best = &r;
            } else if (!best || (best->retired_before > native_lockstep_retired_hint &&
                                 r.retired_before < best->retired_before)) {
                best = &r;
            }
        }
        if (best) return static_cast<u8>(best->value);
        fprintf(stderr,
                "[x86-native-lockstep] page READ8 history unavailable %08x@%u "
                "before future write @%u\n",
                physical, native_lockstep_retired_hint, next_write);
        native_lockstep_abort_access_compare();
    }
    const u8 value = ls.read8(ls.raw_bus_ptr, physical);
    ls.page_reads.push_back({physical, value, native_lockstep_retired_hint, 1});
    return value;
}

template<variants V>
u32 core<V>::native_lockstep_page_read32(u32 physical, bool historical) {
    auto &ls = *native_lockstep;
    if (ls.replaying && historical) {
        u32 next_write = UINT32_MAX;
        for (const auto &w : ls.writes) {
            if (w.retired_before < native_lockstep_retired_hint) continue;
            const u64 w0 = w.address, w1 = w0 + w.size;
            const u64 r0 = physical, r1 = r0 + 4;
            if (w0 < r1 && r0 < w1)
                next_write = std::min(next_write, w.retired_before);
        }
        if (next_write == UINT32_MAX)
            return native_lockstep_page_read32(physical, false);
        const native_lockstep_access *best = nullptr;
        for (const auto &r : ls.page_reads) {
            if (r.address != physical || r.size != 4 || r.retired_before >= next_write) continue;
            if (r.retired_before <= native_lockstep_retired_hint) {
                if (!best || best->retired_before > native_lockstep_retired_hint ||
                    r.retired_before > best->retired_before) best = &r;
            } else if (!best || (best->retired_before > native_lockstep_retired_hint &&
                                 r.retired_before < best->retired_before)) {
                best = &r;
            }
        }
        if (best) return best->value;
        fprintf(stderr,
                "[x86-native-lockstep] page READ32 history unavailable %08x@%u "
                "before future write @%u\n",
                physical, native_lockstep_retired_hint, next_write);
        native_lockstep_abort_access_compare();
    }
    u32 value;
    if (ls.read32) value = ls.read32(ls.raw_bus_ptr, physical);
    else if (ls.read16)
        value = u32(ls.read16(ls.raw_bus_ptr, physical)) |
                (u32(ls.read16(ls.raw_bus_ptr, physical + 2)) << 16);
    else
        value = u32(ls.read8(ls.raw_bus_ptr, physical)) |
                (u32(ls.read8(ls.raw_bus_ptr, physical + 1)) << 8) |
                (u32(ls.read8(ls.raw_bus_ptr, physical + 2)) << 16) |
                (u32(ls.read8(ls.raw_bus_ptr, physical + 3)) << 24);
    if (historical)
        ls.page_reads.push_back({physical, value, native_lockstep_retired_hint, 4});
    return value;
}

template<variants V>
void core<V>::native_lockstep_page_write8(u32 physical, u8 value) {
    auto &ls = *native_lockstep;
    if (!ls.replaying) {
        ls.write8(ls.raw_bus_ptr, physical, value);
        return;
    }
    // Primary already applied the architecturally authoritative A/D transitions. Native and
    // interpreted access order may legitimately make different walker writes (for example, one
    // starts with a cached translation while the other performs a cold walk). These are CPU
    // microarchitectural side effects, not guest data writes, so the shadow neither reapplies nor
    // compares them; subsequent architectural PTE reads observe the primary's real memory.
}

#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__) && \
    !defined(PC_CI_NATIVE_GPR_PIN_CALLER)
__attribute__((naked, noinline)) static void x86_gpr_pin_capture(u32 *);
#endif

template<variants V>
void core<V>::native_lockstep_begin(u32 byte_span, bool single_artifact) {
    if (!native_lockstep) {
        native_lockstep = std::make_unique<native_lockstep_diag>();
        if (tlb) {
            native_lockstep->shadow_tlb = std::make_unique<tlb_entry[]>(2048);
            memcpy(native_lockstep->shadow_tlb.get(), tlb.get(), sizeof(tlb_entry) * 2048);
        }
    }
    auto &ls = *native_lockstep;
    ls.active = true;
    ls.raw_access_seen = false;
    ls.tlb_primary_touched.reset();
    ls.tlb_shadow_synced.reset();
    ls.reads.clear(); ls.writes.clear(); ls.page_reads.clear(); ls.rep_deadlines.clear();
    ls.boundaries.clear(); ls.replaying = false;
    ls.raw_bus_ptr = bus_ptr;
    ls.read8 = read8; ls.read16 = read16; ls.read32 = read32;
    ls.write8 = write8; ls.write16 = write16; ls.write32 = write32;
    ls.in8 = in8; ls.in16 = in16; ls.in32 = in32;
    ls.out8 = out8; ls.out16 = out16; ls.out32 = out32;
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
    // A filtered lockstep can arm from native_burst_step between hard-linked artifacts, while
    // x21-x28 are still authoritative and the memory REGS image is intentionally stale. Snapshot
    // a copy without clearing native_gpr_pins_live; the primary burst must continue unchanged.
#if defined(PC_CI_NATIVE_GPR_PIN_CALLER)
    // Unlike the callee-saved bank, caller-saved pins cannot be captured by an ordinary C helper:
    // passing the destination pointer would itself overwrite pinned x0.  Every generated-to-C
    // seam must publish and relinquish this bank before C can arm lockstep, so fail immediately if
    // the diagnostic ever discovers a missing seam.
    if (native_gpr_pins_live) {
        fprintf(stderr, "x86 caller-saved GPR pins reached lockstep arm while still live\n");
        abort();
    }
#else
    if (native_gpr_pins_live) x86_gpr_pin_capture(&regs.EAX);
#endif
#endif
    native_lockstep_save(ls.before);
    ls.code_linear = segd[SEG_CS].base + regs.EIP;
    ls.code.resize(byte_span);
    for (u32 n = 0; n < byte_span; n++)
        ls.code[n] = native_lockstep_fetch(ls.code_linear + n);
    ls.fast_ram_limit = fast_ram_limit; ls.fast_ram_no_debug_limit = fast_ram_no_debug_limit;
    ls.software_mmu_enabled = software_mmu_enabled; ls.stack_cache_enabled = stack_cache_enabled;
    ls.cached_chain_host_mmu = cached_chain_host_mmu;
    ls.master_before = cached_chain_master_cycles ? *cached_chain_master_cycles : 0;
    ls.primary_retired0 = cached_chain_retired;
    native_lockstep_retired_base = cached_chain_retired;
    native_lockstep_retired_hint = 0;
    native_lockstep_single_artifact = single_artifact;
    // The recording callbacks below hide fast RAM, so the primary cannot retain direct host-page
    // shortcuts either.  Clear them before capturing the entry boundary: replay restores this
    // snapshot verbatim, and a pre-clear snapshot would let only the shadow bypass the guest-data
    // FIFO and architectural page-walk history.
    invalidate_tlb_host_pages();
    ls.boundaries.push_back({0, regs.EIP, ls.master_before, regs});
    if (tlb)
        memcpy(ls.boundaries.back().tlb.data(), tlb.get(), sizeof(tlb_entry) * 2048);
    bus_ptr = this;
    read8 = &core::native_ls_read8; read16 = &core::native_ls_read16; read32 = &core::native_ls_read32;
    write8 = &core::native_ls_write8; write16 = &core::native_ls_write16; write32 = &core::native_ls_write32;
    in8 = &core::native_ls_in8; in16 = &core::native_ls_in16; in32 = &core::native_ls_in32;
    out8 = &core::native_ls_out8; out16 = &core::native_ls_out16; out32 = &core::native_ls_out32;
    fast_ram_limit = 0; software_mmu_enabled = false; stack_cache_enabled = false;
    cached_chain_host_mmu = false;
    invalidate_stack_cache();
}

template<variants V>
void core<V>::native_lockstep_tlb_touch(u32 index) {
    auto &ls = *native_lockstep;
    if (!ls.replaying) {
        if (!ls.tlb_primary_touched.test(index)) {
            ls.tlb_pre[index] = tlb[index];
            ls.tlb_primary_touched.set(index);
        }
        return;
    }
    if (ls.tlb_shadow_synced.test(index)) return;
    // During replay, shadow_tlb owns the completed primary cache because finish() swapped the two
    // pointers. If primary never touched this slot, that completed value is also its pre-block
    // value; otherwise use the sparse journal entry captured on primary's first access.
    tlb[index] = ls.tlb_primary_touched.test(index)
        ? ls.tlb_pre[index]
        : ls.shadow_tlb[index];
    ls.tlb_shadow_synced.set(index);
}

template<variants V>
void core<V>::native_lockstep_abandon_primary() {
    auto &ls = *native_lockstep;
    ls.active = false;
    ls.replaying = false;
    bus_ptr = ls.raw_bus_ptr;
    read8 = ls.read8; read16 = ls.read16; read32 = ls.read32;
    write8 = ls.write8; write16 = ls.write16; write32 = ls.write32;
    in8 = ls.in8; in16 = ls.in16; in32 = ls.in32;
    out8 = ls.out8; out16 = ls.out16; out32 = ls.out32;
    fast_ram_limit = ls.fast_ram_limit; fast_ram_no_debug_limit = ls.fast_ram_no_debug_limit;
    software_mmu_enabled = ls.software_mmu_enabled; stack_cache_enabled = ls.stack_cache_enabled;
    cached_chain_host_mmu = false; // the escaping chain must not resume its old fast-memory policy
    invalidate_stack_cache();
    ls.reads.clear(); ls.writes.clear(); ls.page_reads.clear(); ls.rep_deadlines.clear();
    native_lockstep_single_artifact = false;
}

template<variants V>
void core<V>::native_lockstep_finish(u64 retired, u32 block_eip) {
    auto &ls = *native_lockstep;
    // A native guard can inspect the next instruction before deciding that the CI must execute
    // it.  Such reads are implementation lookahead, not accesses made by the retired prefix the
    // shadow is about to replay.  They form a suffix because retirement is monotonic.  Writes are
    // intentionally not forgiven: publishing a write before retirement would be a real bug.
    // A primary access is stamped with the number of instructions retired before it.  Therefore
    // an access made by the final retired instruction in a one-instruction block is stamped 0,
    // while any implementation lookahead after all retired instructions is stamped `retired`.
    // Keep the former and discard only the latter suffix.
    while (!ls.reads.empty() && ls.reads.back().retired_before >= retired)
        ls.reads.pop_back();
    while (!ls.page_reads.empty() && ls.page_reads.back().retired_before >= retired)
        ls.page_reads.pop_back();
    native_lockstep_snapshot native_after{};
    native_lockstep_save(native_after);
    const u32 saved_chain_retired = cached_chain_retired;
    const bool saved_chain_active = cached_chain_active;
    const bool saved_virtual_end = virtual_end();
    const u64 saved_master = cached_chain_master_cycles ? *cached_chain_master_cycles : 0;

    if (tlb && ls.shadow_tlb) std::swap(tlb, ls.shadow_tlb);
    native_lockstep_load(ls.before);
    if (tlb && !ls.boundaries.empty()) {
        // Generated software-DTLB hits do not call native_lockstep_tlb_touch(), so the sparse
        // first-touch journal cannot discover a stale-but-valid translation consumed wholly
        // inline by the primary. Start the shadow from the exact complete pre-burst logical TLB
        // image. Both cores then evolve independently; boundary snapshots still expose any
        // subsequent logical divergence. This is essential when the guest has made a PTE
        // non-present without invalidating the still-live hardware translation.
        memcpy(tlb.get(), ls.boundaries.front().tlb.data(), sizeof(tlb_entry) * 2048);
        ls.tlb_shadow_synced.set();
    }
    if (cached_chain_master_cycles) *cached_chain_master_cycles = ls.master_before;
    ls.replaying = true;
    ls.access_mismatch = false;
    cached_chain_active = false;
    cached_chain_host_mmu = false;
    invalidate_tlb_host_pages();
    executing_cell = nullptr;
    virtual_end() = false;
    std::vector<u32> shadow_eips;
    shadow_eips.reserve(static_cast<size_t>(retired));
    for (u64 n = 0; n < retired; n++) {
        native_lockstep_retired_hint = static_cast<u32>(n);
        shadow_eips.push_back(regs.EIP);
        const auto stale_access = [&](const auto &q, const char *kind) {
            if (q.empty() || q.front().retired_before >= n) return false;
            const auto &a = q.front();
            fprintf(stderr,
                    "[x86-native-lockstep] shadow omitted native %s in previous instruction: "
                    "shadow-insn=%llu current-eip=%08x access=%08x/%u "
                    "primary-before=%u\n",
                    kind, static_cast<unsigned long long>(n), regs.EIP, a.address, a.size,
                    a.retired_before);
            const size_t lo = shadow_eips.size() > 9 ? shadow_eips.size() - 9 : 0;
            fprintf(stderr, "[x86-native-lockstep] recent shadow EIPs:");
            for (size_t k = lo; k < shadow_eips.size(); k++)
                fprintf(stderr, " %zu:%08x", k, shadow_eips[k]);
            fputc('\n', stderr);
            return true;
        };
        if (stale_access(ls.reads, "read") || stale_access(ls.writes, "write")) {
            ls.access_mismatch = true;
            ls.failures++;
            break;
        }
        for (const auto &b : ls.boundaries) {
            if (b.retired_before != n) continue;
            // The loop publishes this reconstructed value immediately before executing the next
            // shadow instruction. At a boundary the pointer still contains the previous
            // instruction's pre-step value, so compare the reconstruction directly.
            const u64 shadow_master =
                ls.master_before + (cycles - ls.before.cycles);
            if (shadow_master != b.master_cycles) {
                fprintf(stderr,
                        "[x86-native-lockstep] boundary master mismatch shadow-insn=%llu "
                        "eip=%08x native=%llu shadow=%llu delta=%lld\n",
                        static_cast<unsigned long long>(n), b.eip,
                        static_cast<unsigned long long>(b.master_cycles),
                        static_cast<unsigned long long>(shadow_master),
                        static_cast<long long>(shadow_master - b.master_cycles));
                ls.access_mismatch = true;
                ls.failures++;
            }
            if (!ls.access_mismatch && tlb && !ls.raw_access_seen) {
                for (u32 ti = 0; ti < 2048; ti++) {
                    // The shadow cache is restored lazily per touched slot. Untouched entries
                    // deliberately retain its persistent prior-run image and are irrelevant
                    // until both executions have actually translated through the slot.
                    if (!ls.tlb_primary_touched.test(ti) ||
                        !ls.tlb_shadow_synced.test(ti))
                        continue;
                    const auto &nt = b.tlb[ti];
                    const auto &it = tlb[ti];
                    if (nt.tag == it.tag && nt.physical_page == it.physical_page &&
                        nt.pte_address == it.pte_address && nt.user_tag == it.user_tag &&
                        nt.permissions == it.permissions)
                        continue;
                    fprintf(stderr,
                            "[x86-native-lockstep] boundary TLB mismatch shadow-insn=%llu "
                            "eip=%08x slot=%u\n"
                            "  native: tag=%08x phys=%08x pte=%08x user=%08x perm=%02x\n"
                            "  shadow: tag=%08x phys=%08x pte=%08x user=%08x perm=%02x\n",
                            static_cast<unsigned long long>(n), b.eip, ti,
                            nt.tag, nt.physical_page, nt.pte_address, nt.user_tag,
                            nt.permissions, it.tag, it.physical_page, it.pte_address,
                            it.user_tag, it.permissions);
                    ls.access_mismatch = true;
                    ls.failures++;
                    break;
                }
            }
            if (regs.EIP != b.eip) {
                fprintf(stderr,
                        "[x86-native-lockstep] boundary mismatch shadow-insn=%llu "
                        "native-eip=%08x shadow-eip=%08x\n",
                        static_cast<unsigned long long>(n), b.eip, regs.EIP);
                ls.access_mismatch = true;
                ls.failures++;
            }
            else if (!ls.access_mismatch && memcmp(&regs, &b.regs, sizeof regs) != 0) {
                fprintf(stderr,
                        "[x86-native-lockstep] boundary state mismatch shadow-insn=%llu "
                        "eip=%08x\n"
                        "  native: eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x "
                        "esi=%08x edi=%08x efl=%08x\n"
                        "  shadow: eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x "
                        "esi=%08x edi=%08x efl=%08x\n",
                        static_cast<unsigned long long>(n), b.eip,
                        b.regs.EAX, b.regs.ECX, b.regs.EDX, b.regs.EBX, b.regs.ESP,
                        b.regs.EBP, b.regs.ESI, b.regs.EDI, b.regs.F.pack(),
                        regs.EAX, regs.ECX, regs.EDX, regs.EBX, regs.ESP, regs.EBP,
                        regs.ESI, regs.EDI, regs.F.pack());
                ls.access_mismatch = true;
                ls.failures++;
            }
            if (!ls.access_mismatch && tlb) {
                // Inline generated DTLB activity has no C hook for the sparse journal. After
                // validating the state observable by both executions, give the next artifact
                // the primary's exact boundary cache image. Native and shadow still execute all
                // translations independently within that artifact.
                memcpy(tlb.get(), b.tlb.data(), sizeof(tlb_entry) * 2048);
                ls.tlb_shadow_synced.set();
            }
            break;
        }
        if (ls.access_mismatch) break;
        // Native REP helpers see the compile-time modeled prefix through
        // cached_block_cycles_before(executing_cell). The generic interpreter intentionally has
        // no cell, so present the equivalent prefix by advancing only this temporary clock copy.
        if (cached_chain_master_cycles)
            *cached_chain_master_cycles = ls.master_before + (cycles - ls.before.cycles);
        const i32 reason = X86_FAULT_SETJMP(native_lockstep_fault_jmp);
        if (reason == 1 && ls.access_mismatch) {
            fprintf(stderr,
                    "[x86-native-lockstep] stopping at first access mismatch block=%08x "
                    "shadow-insn=%llu eip=%08x\n",
                    block_eip, static_cast<unsigned long long>(n), regs.EIP);
            break;
        }
        if (reason == 1) {
            fprintf(stderr,
                    "[x86-native-lockstep] shadow fault block=%08x insn=%llu eip=%08x cr2=%08x\n",
                    block_eip, static_cast<unsigned long long>(n), regs.EIP, regs.CR2);
            finish_fault_step();
        }
        else if (reason == 2) { /* architectural state was committed before the boundary escape */ }
        else if (reason == 3) { fprintf(stderr, "[x86-native-lockstep] unexpected host-MMU bail\n"); ls.failures++; }
        else step_unchecked_impl(false, true); // ordinary decoder/interpreter, never the CI
    }
    native_lockstep_snapshot interp_after{};
    native_lockstep_save(interp_after);

    const bool regs_diff = memcmp(&native_after.regs, &interp_after.regs, sizeof(REGS)) != 0;
    const bool seg_diff = memcmp(native_after.segd, interp_after.segd, sizeof native_after.segd) != 0;
    // Compare every retained payload, including empty-tagged slots.  The interpreter preserves
    // those bits and architectural save operations can expose them; TOP2 is an execution cache,
    // not a second x87 state model, so its virtual transformations must match exactly.
    bool fp_value_diff = native_after.fpu_native_wide_mask !=
                         interp_after.fpu_native_wide_mask;
    for (u32 k = 0; k < 8 && !fp_value_diff; k++) {
        if (native_after.fpu_mode == 2) {
            const bool wide = native_after.fpu_native_wide_mask & (1u << k);
            fp_value_diff = native_after.fpu_precision == X87::core::NATIVE_FP32 && !wide
                ? X87::core::native_bits(native_after.fpu_st_f[k]) !=
                      X87::core::native_bits(interp_after.fpu_st_f[k])
                : X87::core::native_bits(native_after.fpu_st_d[k]) !=
                      X87::core::native_bits(interp_after.fpu_st_d[k]);
        }
        else {
            fp_value_diff = memcmp(&native_after.fpu_st[k], &interp_after.fpu_st[k],
                                   sizeof(floatx80)) != 0;
        }
    }
    bool mmx_diff = native_after.fpu_mmx_raw_mask != interp_after.fpu_mmx_raw_mask;
    for (u32 k = 0; k < 8 && !mmx_diff; k++)
        if ((native_after.fpu_mmx_raw_mask & (1u << k)) &&
            native_after.fpu_mmx[k] != interp_after.fpu_mmx[k])
            mmx_diff = true;
    const bool fp_diff = fp_value_diff || mmx_diff ||
                         memcmp(native_after.fpu_tag, interp_after.fpu_tag, sizeof native_after.fpu_tag) != 0 ||
                         native_after.fpu_cw != interp_after.fpu_cw || native_after.fpu_sw != interp_after.fpu_sw ||
                         native_after.fpu_top != interp_after.fpu_top || native_after.fpu_opcode != interp_after.fpu_opcode ||
                         native_after.fpu_ins_off != interp_after.fpu_ins_off || native_after.fpu_data_off != interp_after.fpu_data_off ||
                         native_after.fpu_ins_sel != interp_after.fpu_ins_sel || native_after.fpu_data_sel != interp_after.fpu_data_sel;
    const bool simd_diff = native_after.mxcsr != interp_after.mxcsr ||
                           memcmp(native_after.xmm, interp_after.xmm,
                                  sizeof native_after.xmm) != 0;
    const bool msr_diff = native_after.tsc_offset != interp_after.tsc_offset ||
                          native_after.msr_sysenter_cs != interp_after.msr_sysenter_cs ||
                          native_after.msr_sysenter_esp != interp_after.msr_sysenter_esp ||
                          native_after.msr_sysenter_eip != interp_after.msr_sysenter_eip ||
                          native_after.mtrr != interp_after.mtrr || native_after.pat != interp_after.pat ||
                          native_after.apic_base != interp_after.apic_base ||
                          native_after.p6_poweron != interp_after.p6_poweron ||
                          native_after.p6_l2 != interp_after.p6_l2;
    const bool cycle_diff = native_after.cycles != interp_after.cycles;
    // Inline x87 and the ordinary interpreter can reach identical architectural state through a
    // different RAM-read shape. Strict FIFO comparison remains the default; architectural-only
    // mode is a divergence-hunting aid that lets a replay continue past those documented seams.
    const bool architectural_only = execution_options.native_diagnostics.replay.architectural_only;
    // Page-table reads are a replay-history supply, not guest-visible data accesses. A raw-window
    // primary may walk while the shadow hits its DTLB, or vice versa; either leaves legitimate
    // history unused. Whenever the shadow does consume history, the helpers above still require
    // exact instruction stamp, address, width, and value ordering.
    const bool access_diff = !ls.reads.empty() || !ls.writes.empty();
    if (regs_diff || seg_diff || fp_diff || simd_diff || msr_diff ||
        (!architectural_only && (cycle_diff || access_diff))) {
        fprintf(stderr,
                "\n==== X86 NATIVE LOCKSTEP DIVERGENCE ====\n"
                "block=%08x n=%llu jit-eip=%08x interp-eip=%08x jit-cyc=%llu interp-cyc=%llu "
                "regs=%d seg=%d x87=%d simd=%d msr=%d reads-left=%zu writes-left=%zu\n",
                block_eip, static_cast<unsigned long long>(retired), native_after.regs.EIP,
                interp_after.regs.EIP, static_cast<unsigned long long>(native_after.cycles),
                static_cast<unsigned long long>(interp_after.cycles), regs_diff, seg_diff, fp_diff,
                simd_diff, msr_diff,
                ls.reads.size(), ls.writes.size());
        if (regs_diff) {
            fprintf(stderr,
                    "  GPR jit:    eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x "
                    "esi=%08x edi=%08x efl=%08x\n"
                    "  GPR interp: eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x "
                    "esi=%08x edi=%08x efl=%08x\n",
                    native_after.regs.EAX, native_after.regs.ECX, native_after.regs.EDX,
                    native_after.regs.EBX, native_after.regs.ESP, native_after.regs.EBP,
                    native_after.regs.ESI, native_after.regs.EDI, native_after.regs.F.pack(),
                    interp_after.regs.EAX, interp_after.regs.ECX, interp_after.regs.EDX,
                    interp_after.regs.EBX, interp_after.regs.ESP, interp_after.regs.EBP,
                    interp_after.regs.ESI, interp_after.regs.EDI, interp_after.regs.F.pack());
        }
        if (fp_diff) {
            // Which slots each side holds wide (its FP64 bank), and those banks: a narrow listing alone
            // cannot show a slot one side keeps wide and the other narrow.
            fprintf(stderr, "  x87 wide jit=%02x interp=%02x mmx-raw jit=%02x interp=%02x\n",
                    native_after.fpu_native_wide_mask, interp_after.fpu_native_wide_mask,
                    native_after.fpu_mmx_raw_mask, interp_after.fpu_mmx_raw_mask);
            if (native_after.fpu_mode == 2)
                for (u32 k = 0; k < 8; k++)
                    fprintf(stderr, "    st_d[%u] jit=%016llx interp=%016llx\n", k,
                            static_cast<unsigned long long>(X87::core::native_bits(native_after.fpu_st_d[k])),
                            static_cast<unsigned long long>(X87::core::native_bits(interp_after.fpu_st_d[k])));
            fprintf(stderr,
                    "  x87 jit:    top=%u cw=%04x sw=%04x op=%04x io=%08x/%04x do=%08x/%04x\n"
                    "  x87 interp: top=%u cw=%04x sw=%04x op=%04x io=%08x/%04x do=%08x/%04x\n",
                    native_after.fpu_top, native_after.fpu_cw, native_after.fpu_sw,
                    native_after.fpu_opcode, native_after.fpu_ins_off, native_after.fpu_ins_sel,
                    native_after.fpu_data_off, native_after.fpu_data_sel,
                    interp_after.fpu_top, interp_after.fpu_cw, interp_after.fpu_sw,
                    interp_after.fpu_opcode, interp_after.fpu_ins_off, interp_after.fpu_ins_sel,
                    interp_after.fpu_data_off, interp_after.fpu_data_sel);
            for (u32 k = 0; k < 8; k++) {
                if (native_after.fpu_mode == 2) {
                    const bool wide = native_after.fpu_native_wide_mask & (1u << k);
                    if (native_after.fpu_precision == X87::core::NATIVE_FP32 && !wide) {
                        const u32 jb = X87::core::native_bits(native_after.fpu_st_f[k]);
                        const u32 ib = X87::core::native_bits(interp_after.fpu_st_f[k]);
                        fprintf(stderr, "    st[%u] jit=%u:%08x interp=%u:%08x%s\n", k,
                                native_after.fpu_tag[k], jb, interp_after.fpu_tag[k], ib,
                                native_after.fpu_tag[k] != interp_after.fpu_tag[k] || jb != ib
                                    ? " <--" : "");
                    } else {
                        const u64 jb = X87::core::native_bits(native_after.fpu_st_d[k]);
                        const u64 ib = X87::core::native_bits(interp_after.fpu_st_d[k]);
                        fprintf(stderr, "    st[%u] jit=%u:%016llx interp=%u:%016llx%s\n", k,
                                native_after.fpu_tag[k], static_cast<unsigned long long>(jb),
                                interp_after.fpu_tag[k], static_cast<unsigned long long>(ib),
                                native_after.fpu_tag[k] != interp_after.fpu_tag[k] || jb != ib
                                    ? " <--" : "");
                    }
                } else {
                    fprintf(stderr,
                            "    st[%u] jit=%u:%04x:%016llx interp=%u:%04x:%016llx%s\n", k,
                            native_after.fpu_tag[k], native_after.fpu_st[k].high,
                            static_cast<unsigned long long>(native_after.fpu_st[k].low),
                            interp_after.fpu_tag[k], interp_after.fpu_st[k].high,
                            static_cast<unsigned long long>(interp_after.fpu_st[k].low),
                            native_after.fpu_tag[k] != interp_after.fpu_tag[k] ||
                            memcmp(&native_after.fpu_st[k], &interp_after.fpu_st[k],
                                   sizeof(floatx80)) != 0 ? " <--" : "");
                }
            }
        }
        if (!ls.reads.empty()) {
            const auto &r = ls.reads.front();
            fprintf(stderr,
                    "  first read left: addr=%08x size=%u value=%08x retired-before=%u\n",
                    r.address, r.size, r.value, r.retired_before);
        }
        if (!ls.writes.empty()) {
            const auto &w = ls.writes.front();
            fprintf(stderr, "  first write left: addr=%08x size=%u value=%08x\n",
                    w.address, w.size, w.value);
        }
        if (!ls.page_reads.empty()) {
            const auto &r = ls.page_reads.front();
            fprintf(stderr,
                    "  first page read left: addr=%08x size=%u value=%08x retired-before=%u\n",
                    r.address, r.size, r.value, r.retired_before);
        }
        fprintf(stderr, "  native boundaries near shadow-insn=%u:",
                native_lockstep_retired_hint);
        for (const auto &b : ls.boundaries) {
            if (b.retired_before + 16 < native_lockstep_retired_hint ||
                b.retired_before > native_lockstep_retired_hint + 16)
                continue;
            fprintf(stderr, " %u:%08x", b.retired_before, b.eip);
        }
        fputc('\n', stderr);
        ls.failures++;
    }

    native_lockstep_load(native_after);
    if (tlb && ls.shadow_tlb) std::swap(tlb, ls.shadow_tlb);
    if (cached_chain_master_cycles) *cached_chain_master_cycles = saved_master;
    cached_chain_retired = saved_chain_retired;
    cached_chain_active = saved_chain_active;
    virtual_end() = saved_virtual_end;
    ls.replaying = false;
    bus_ptr = ls.raw_bus_ptr;
    read8 = ls.read8; read16 = ls.read16; read32 = ls.read32;
    write8 = ls.write8; write16 = ls.write16; write32 = ls.write32;
    in8 = ls.in8; in16 = ls.in16; in32 = ls.in32;
    out8 = ls.out8; out16 = ls.out16; out32 = ls.out32;
    fast_ram_limit = ls.fast_ram_limit; fast_ram_no_debug_limit = ls.fast_ram_no_debug_limit;
    software_mmu_enabled = ls.software_mmu_enabled; stack_cache_enabled = ls.stack_cache_enabled;
    cached_chain_host_mmu = ls.cached_chain_host_mmu;
    invalidate_stack_cache();
    ls.reads.clear(); ls.writes.clear(); ls.page_reads.clear(); ls.rep_deadlines.clear(); ls.blocks++;
    ls.active = false;
    native_lockstep_single_artifact = false;
    if (ls.blocks == 1) fprintf(stderr, "[x86-native-lockstep] enabled (native primary vs plain interpreter FIFO replay)\n");
    if (ls.failures) {
        fprintf(stderr, "[x86-native-lockstep] aborting after divergence in block %08x\n",
                block_eip);
        // Identify the divergent target: the guest code bytes the verifier captured, plus the
        // architectural entry state, so the mismatch can be read as instructions instead of
        // inferred from bus traffic.
        fprintf(stderr, "[x86-native-lockstep] code linear=%08x span=%zu bytes:",
                ls.code_linear, ls.code.size());
        for (size_t i = 0; i < ls.code.size() && i < 1024; i++)
            fprintf(stderr, "%s%02x", (i % 16) ? " " : "\n  ", ls.code[i]);
        // The block's generated host code, for disassembly where the build is (x86-64 on Windows).
        fprintf(stderr, "\n[x86-native-lockstep] host code at %p, %zu bytes:", ls.host_code, ls.host_code_len);
        for (size_t i = 0; ls.host_code && i < ls.host_code_len && i < 16384; i++)
            fprintf(stderr, "%s%02x", (i % 32) ? " " : "\n  ", static_cast<const u8 *>(ls.host_code)[i]);
        fprintf(stderr, "\n[x86-native-lockstep] entry EIP=%08x EAX=%08x ECX=%08x EDX=%08x EBX=%08x "
                        "ESP=%08x EBP=%08x ESI=%08x EDI=%08x EFL=%08x DF=%d cycles=%llu\n",
                ls.before.regs.EIP, ls.before.regs.EAX, ls.before.regs.ECX, ls.before.regs.EDX,
                ls.before.regs.EBX, ls.before.regs.ESP, ls.before.regs.EBP, ls.before.regs.ESI,
                ls.before.regs.EDI, ls.before.regs.F.pack(), ls.before.regs.F.DF,
                static_cast<unsigned long long>(ls.before.cycles));
        fprintf(stderr, "[x86-native-lockstep] entry x87 top=%u cw=%04x sw=%04x tags=",
                ls.before.fpu_top, ls.before.fpu_cw, ls.before.fpu_sw);
        for (u32 k = 0; k < 8; k++) fprintf(stderr, "%u", ls.before.fpu_tag[k]);
        fprintf(stderr, " values=");
        for (u32 k = 0; k < 8; k++) {
            const u64 bits = ls.before.fpu_precision == X87::core::NATIVE_FP32
                ? X87::core::native_bits(ls.before.fpu_st_f[k])
                : X87::core::native_bits(ls.before.fpu_st_d[k]);
            fprintf(stderr, "%s%llx", k ? "," : "",
                    static_cast<unsigned long long>(bits));
        }
        fputc('\n', stderr);
        abort();
    }
}
