template<variants V>
void core<V>::advance_decoded_eip(u8 length) {
    if (traits::isa386 && segd[SEG_CS].db) regs.EIP += length;
    else regs.IP += length;
}

template<variants V>
u8 core<V>::immediate8() {
    if (executing_cell) {
        const u32 value = immediate_index++ == 0
                              ? executing_cell->immediate0
                              : static_cast<u32>(executing_cell->ea.displacement);
        return static_cast<u8>(value);
    }
    return fetch8();
}

template<variants V>
u16 core<V>::immediate16() {
    if (executing_cell) {
        const u32 value = immediate_index++ == 0
                              ? executing_cell->immediate0
                              : static_cast<u32>(executing_cell->ea.displacement);
        return static_cast<u16>(value);
    }
    return fetch16();
}

template<variants V>
u32 core<V>::immediate32() {
    if (executing_cell) {
        return immediate_index++ == 0
                   ? executing_cell->immediate0
                   : static_cast<u32>(executing_cell->ea.displacement);
    }
    return fetch32();
}

template<variants V>
u8 core<V>::raw_modrm() {
    if (executing_cell) return executing_cell->modrm;
    return fetch8();
}

template<variants V>
void core<V>::calculate_decoded_ea(const decoded_ea &ea) {
    d.ea_is_reg = ea.is_reg;
    d.ea_uses_esp = !ea.is_reg && ea.address32 && ea.base == 4;
    if (ea.is_reg) return;
    u32 off = static_cast<u32>(ea.displacement);
    if (ea.base != 0xFF) off += ea.address32 ? *reg32[ea.base] : *reg16[ea.base];
    if (ea.index != 0xFF) {
        const u32 index = ea.address32 ? *reg32[ea.index] : *reg16[ea.index];
        off += index << ea.scale;
    }
    if (!ea.address32) off &= 0xFFFF;
    d.ea_off = off;
    d.ea_seg = data_seg(ea.default_seg);
    d.undefined_sib = ea.undefined_sib;
}

template<variants V>
void core<V>::note_code_write(u32 physical, u32 size) {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (para_check && para_check->interpreting) {
        for (u32 page = physical >> 12; size && page <= (physical + size - 1) >> 12; page++)
            if (physical_page_sourced(page << 12)) para_check->code_store = true;
        return;
    }
#endif
    if (!code_page_version || !size) return;
    const u32 first = physical >> 12;
    const u32 last = (physical + size - 1) >> 12;
    for (u32 page = first; page <= last; page++) {
        const u32 lo = page == first ? physical : page << 12;
        const u32 hi = page == last ? physical + size : (page + 1) << 12;
        bump_code_page_span(lo, hi - lo);
    }
}

template<variants V>
u16 core<V>::rd16(u32 seg, u32 off) {
#if defined(PC_MEMORY_TIMING)
    return memory_timing_call(phys(seg, off), 2, false, [&]() -> u16 {
#endif

    span_chk(seg, off, 2);
    if (traits::word_ffff_gp && off == 0xFFFF) {
        if (!d.string_op) fault(13);
        d.gp_after = d.abort_now = true; // wrapped string read commits
        u16 lo = rd8(seg, off);
        // no segment wrap: the second byte carries into the next linear page (HMA behavior)
        return lo | (static_cast<u16>(call_out(read8, (phys(seg, off) + 1) & traits::addr_mask)) << 8);
    }
    const u32 lin = phys(seg, off);
#if defined(PC_CI_RUNTIME_PROFILES)
    note_read_span(lin, 2);
#endif
    if (one_page(lin, off, 2)) {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (native_lockstep && bus_ptr == this)
            return read_physical<u16>(xlate(lin, false));
#endif
#if !defined(PC_CI_RAW_ONLY)
        if (software_mmu_active()) {
            if (const u8 *r = software_mmu_at(lin, 2, false))
                return static_cast<u16>(r[0] | (r[1] << 8));
        } else if (const u8 *r = host_mmu_read_at(lin, 2)) {
            return static_cast<u16>(r[0] | (r[1] << 8));
        }
#else
        const prepared_host_access prepared = prepare_host_access(lin, 2, false);
        if (const u8 *r = prepared.host)
            return static_cast<u16>(r[0] | (r[1] << 8));
#endif
        const u32 p =
#if defined(PC_CI_RAW_ONLY)
            prepared.translated ? prepared.physical :
#endif
            xlate(lin, false);
        if (const u8 *r = ram_at(p, 2)) return static_cast<u16>(r[0] | (r[1] << 8));
        return phys_r16(p);
    }
    u16 lo = rd8(seg, off);
    return lo | (static_cast<u16>(rd8(seg, succ(off, 1))) << 8);

#if defined(PC_MEMORY_TIMING)
    });
#endif
}

template<variants V>
void core<V>::wr16(u32 seg, u32 off, u16 val) {
#if defined(PC_MEMORY_TIMING)
    return memory_timing_call(phys(seg, off), 2, true, [&]() -> void {
#endif

    span_chk(seg, off, 2);
    if (traits::word_ffff_gp && off == 0xFFFF) {
        d.gp_after = true; // write COMMITS, #GP delivered after; second byte carries linearly (no wrap)
        wr8(seg, off, val & 0xFF);
        call_out(write8, (phys(seg, off) + 1) & traits::addr_mask, val >> 8);
        return;
    }
    const u32 lin = phys(seg, off);
    if (one_page(lin, off, 2)) {
        if (traits::isa386 && (regs.CR0 & 1) && !regs.F.VM && !segd[seg].wr) fault_err(13, 0);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (native_lockstep && bus_ptr == this) {
            write_physical<u16>(xlate(lin, true), val);
            return;
        }
#endif
#if !defined(PC_CI_RAW_ONLY)
        u32 direct_physical{};
        if (software_mmu_active()) {
            if (u8 *r = software_mmu_at(lin, 2, true, &direct_physical)) {
                store_direct(r, val);
                bump_code_page_span(direct_physical, 2);
                return;
            }
        }
#else
        const prepared_host_access prepared = prepare_host_access(lin, 2, true);
        if (u8 *r = prepared.host) {
            store_direct(r, val);
            return;
        }
#endif
        const u32 p =
#if defined(PC_CI_RAW_ONLY)
            prepared.translated ? prepared.physical :
#endif
            xlate(lin, true);
        note_code_write(p, 2);
        if (u8 *r = ram_at(p, 2)) {
            r[0] = static_cast<u8>(val);
            r[1] = static_cast<u8>(val >> 8);
            return;
        }
        phys_w16(p, val);
        return;
    }
    wr_probe(seg, off, 2);
    wr8(seg, off, val & 0xFF);
    wr8(seg, succ(off, 1), val >> 8);

#if defined(PC_MEMORY_TIMING)
    });
#endif
}

template<variants V>
u32 core<V>::rd32(u32 seg, u32 off) {
#if defined(PC_MEMORY_TIMING)
    return memory_timing_call(phys(seg, off), 4, false, [&]() -> u32 {
#endif

    span_chk(seg, off, 4);
    const u32 lin = phys(seg, off);
#if defined(PC_CI_RUNTIME_PROFILES)
    note_read_span(lin, 4);
#endif
    if (one_page(lin, off, 4)) {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (native_lockstep && bus_ptr == this) {
            return read_physical<u32>(xlate(lin, false));
        }
#endif
#if !defined(PC_CI_RAW_ONLY)
        if (software_mmu_active()) {
            if (const u8 *r = software_mmu_at(lin, 4, false))
                return r[0] | (r[1] << 8) | (r[2] << 16) |
                       (static_cast<u32>(r[3]) << 24);
        } else if (const u8 *r = host_mmu_read_at(lin, 4)) {
            return r[0] | (r[1] << 8) | (r[2] << 16) |
                   (static_cast<u32>(r[3]) << 24);
        }
#else
        const prepared_host_access prepared = prepare_host_access(lin, 4, false);
        if (const u8 *r = prepared.host)
            return r[0] | (r[1] << 8) | (r[2] << 16) |
                   (static_cast<u32>(r[3]) << 24);
#endif
        const u32 p =
#if defined(PC_CI_RAW_ONLY)
            prepared.translated ? prepared.physical :
#endif
            xlate(lin, false);
        if (const u8 *r = ram_at(p, 4))
            return r[0] | (r[1] << 8) | (r[2] << 16) | (static_cast<u32>(r[3]) << 24);
        return phys_r32(p);
    }
    u32 lo = rd16(seg, off);
    return lo | (static_cast<u32>(rd16(seg, succ(off, 2))) << 16);

#if defined(PC_MEMORY_TIMING)
    });
#endif
}

template<variants V>
void core<V>::wr32(u32 seg, u32 off, u32 val) {
#if defined(PC_MEMORY_TIMING)
    return memory_timing_call(phys(seg, off), 4, true, [&]() -> void {
#endif

    span_chk(seg, off, 4);
    const u32 lin = phys(seg, off);
    if (one_page(lin, off, 4)) {
        if (traits::isa386 && (regs.CR0 & 1) && !regs.F.VM && !segd[seg].wr) fault_err(13, 0);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (native_lockstep && bus_ptr == this) {
            write_physical<u32>(xlate(lin, true), val);
            return;
        }
#endif
#if !defined(PC_CI_RAW_ONLY)
        u32 direct_physical{};
        if (software_mmu_active()) {
            if (u8 *r = software_mmu_at(lin, 4, true, &direct_physical)) {
                store_direct(r, val);
                bump_code_page_span(direct_physical, 4);
                return;
            }
        }
#else
        const prepared_host_access prepared = prepare_host_access(lin, 4, true);
        if (u8 *r = prepared.host) {
            store_direct(r, val);
            return;
        }
#endif
        const u32 p =
#if defined(PC_CI_RAW_ONLY)
            prepared.translated ? prepared.physical :
#endif
            xlate(lin, true);
        note_code_write(p, 4);
        if (u8 *r = ram_at(p, 4)) {
            r[0] = static_cast<u8>(val);
            r[1] = static_cast<u8>(val >> 8);
            r[2] = static_cast<u8>(val >> 16);
            r[3] = static_cast<u8>(val >> 24);
            return;
        }
        phys_w32(p, val);
        return;
    }
    wr_probe(seg, off, 4);
    wr16(seg, off, val & 0xFFFF);
    wr16(seg, succ(off, 2), val >> 16);

#if defined(PC_MEMORY_TIMING)
    });
#endif
}

template<variants V>
u8 core<V>::fetch8() {
    if (executing_cell) abort();
    // fetch-pointer width follows CS.D: 32-bit code fetches at full EIP; 16-bit code wraps IP at 64K
    const bool cs32 = traits::isa386 && segd[SEG_CS].db;
    if (traits::isa286 && !cs32 && d.fetched && regs.IP == 0) fault(13); // code fetch past segment limit
    if (traits::isa286 && d.fetched >= (traits::isa386 ? 15u : 10u)) fault(13); // 286: 10-byte limit, 386: 15
    const u32 off = cs32 ? regs.EIP : regs.IP;
    span_chk(SEG_CS, off, 1);
    const u32 linear = phys(SEG_CS, off);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    u8 value;
    if (native_lockstep && native_lockstep->replaying) {
        value = native_lockstep_fetch(linear);
    } else if (para_check && (para_check->interpreting || para_check->consuming)) {
        value = para_check->read8(para_check->bus, translate_fetch(linear));
    } else {
        const u32 physical = translate_fetch(linear);
        const u8 *ram = ram_at(physical, 1);
        value = ram ? *ram : read8(bus_ptr, physical);
    }
#else
    const u32 physical = translate_fetch(linear);
    const u8 *ram = ram_at(physical, 1);
    const u8 value = ram ? *ram : read8(bus_ptr, physical);
#endif
    if (cs32) {
        regs.EIP++;
    } else {
        regs.IP++;
    }
    d.fetched++;
    return value;
}

template<variants V>
u16 core<V>::fetch16() {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (native_lockstep && native_lockstep->replaying) {
        const u16 lo = fetch8();
        return static_cast<u16>(lo | (static_cast<u16>(fetch8()) << 8));
    }
#endif
    const bool cs32 = traits::isa386 && segd[SEG_CS].db;
    const u32 off = cs32 ? regs.EIP : regs.IP;
    const u32 max_len = traits::isa386 ? 15u : 10u;
    const bool length_ok = !traits::isa286 || d.fetched + 2 <= max_len;
    const bool offset_ok = cs32 ? off + 2 > off : off <= 0xFFFEu;
    if (length_ok && offset_ok) {
        if (!traits::isa386 || static_cast<u64>(off) + 1 <= segd[SEG_CS].limit) {
            const u32 lin = phys(SEG_CS, off);
            if ((lin & 0xFFFu) <= 0xFFEu) {
                const u32 p = translate_fetch(lin);
                if (const u8 *r = ram_at(p, 2)) {
                    if (cs32) regs.EIP += 2;
                    else regs.IP += 2;
                    d.fetched += 2;
                    return static_cast<u16>(r[0] | (r[1] << 8));
                }
            }
        }
    }
    u16 lo = fetch8();
    return lo | (static_cast<u16>(fetch8()) << 8);
}

template<variants V>
u32 core<V>::fetch32() {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (native_lockstep && native_lockstep->replaying) {
        const u32 b0 = fetch8(), b1 = fetch8(), b2 = fetch8(), b3 = fetch8();
        return b0 | (b1 << 8) | (b2 << 16) | (b3 << 24);
    }
#endif
    const bool cs32 = traits::isa386 && segd[SEG_CS].db;
    const u32 off = cs32 ? regs.EIP : regs.IP;
    const u32 max_len = traits::isa386 ? 15u : 10u;
    const bool length_ok = !traits::isa286 || d.fetched + 4 <= max_len;
    const bool offset_ok = cs32 ? off + 4 > off : off <= 0xFFFCu;
    if (length_ok && offset_ok) {
        if (!traits::isa386 || static_cast<u64>(off) + 3 <= segd[SEG_CS].limit) {
            const u32 lin = phys(SEG_CS, off);
            if ((lin & 0xFFFu) <= 0xFFCu) {
                const u32 p = translate_fetch(lin);
                if (const u8 *r = ram_at(p, 4)) {
                    if (cs32) regs.EIP += 4;
                    else regs.IP += 4;
                    d.fetched += 4;
                    return r[0] | (r[1] << 8) | (r[2] << 16) |
                           (static_cast<u32>(r[3]) << 24);
                }
            }
        }
    }
    u32 lo = fetch16();
    return lo | (static_cast<u32>(fetch16()) << 16);
}

template<variants V>
u32 core<V>::data_seg(u32 def) {
    return d.seg_override < 0 ? def : static_cast<u32>(d.seg_override);
}

template<variants V>
__attribute__((always_inline))
void core<V>::fetch_modrm() {
    if (executing_cell) {
        // POP r/m computes an ESP-based destination after the pop has advanced ESP.
        if (d.opcode == 0x8F) calculate_decoded_ea(executing_cell->ea);
        if (d.has_lock && traits::isa386) lock_check();
        return;
    }
    decode_modrm();
}

template<variants V>
__attribute__((noinline))
void core<V>::decode_modrm() {
    d.modrm = raw_modrm();
    if (d.has_lock && traits::isa386) lock_check();
    if (d.asize32) calc_ea32();
    else calc_ea();
}

// 32-bit addressing (0x67): base/index/scale via SIB, disp8/disp32
template<variants V>
void core<V>::calc_ea32() {
    u32 mod = d.modrm >> 6;
    u32 rm = d.modrm & 7;
    d.ea_uses_esp = false;
    if (mod == 3) {
        d.ea_is_reg = true;
        return;
    }
    d.ea_is_reg = false;
    u32 off = 0;
    u32 def = SEG_DS;
    u32 base_reg = rm;
    bool has_base = true;
    if (rm == 4) { // SIB
        u8 sib = fetch8();
        u32 scale = sib >> 6;
        u32 idx = (sib >> 3) & 7;
        base_reg = sib & 7;
        if (idx != 4) off += *reg32[idx] << scale;
        else if (scale) { // no index with a scale: Intel leaves this row undefined
            d.undefined_sib = true;
        }
        if (base_reg == 5 && mod == 0) {
            const u32 displacement = fetch32();
            off += displacement;
            has_base = false;
        }
    } else if (rm == 5 && mod == 0) {
        const u32 displacement = fetch32();
        off += displacement;
        has_base = false;
    }
    if (has_base) {
        d.ea_uses_esp = base_reg == 4;
        off += *reg32[base_reg];
        if (base_reg == 4 || base_reg == 5) def = SEG_SS; // esp/ebp-based
    }
    if (mod == 1) {
        const i32 displacement = sign_extend<8>(fetch8());
        off += static_cast<u32>(displacement);
    } else if (mod == 2) {
        const u32 displacement = fetch32();
        off += displacement;
    }
    d.ea_off = off;
    d.ea_seg = data_seg(def);
}

template<variants V>
void core<V>::calc_ea() {
    u32 mod = d.modrm >> 6;
    u32 rm = d.modrm & 7;
    d.ea_uses_esp = false; // SP is not encodable as a 16-bit addressing base
    if (mod == 3) {
        d.ea_is_reg = true;
        return;
    }
    d.ea_is_reg = false;
    u16 off = 0;
    u32 def = SEG_DS;
    switch (rm) {
        case 0:
            off = regs.BX + regs.SI;
            break;
        case 1:
            off = regs.BX + regs.DI;
            break;
        case 2:
            off = regs.BP + regs.SI; def = SEG_SS;
            break;
        case 3:
            off = regs.BP + regs.DI; def = SEG_SS;
            break;
        case 4:
            off = regs.SI;
            break;
        case 5:
            off = regs.DI;
            break;
        case 6:
            if (mod == 0) {
                off = fetch16();
            } else {
                off = regs.BP; def = SEG_SS;
            }
            break;
        case 7:
            off = regs.BX;
            break;
        default: break;
    }
    if (mod == 1) {
        const i32 displacement = sign_extend<8>(fetch8());
        off += static_cast<u16>(displacement);
    } else if (mod == 2) {
        const u16 displacement = fetch16();
        off += displacement;
    }
    d.ea_off = off;
    d.ea_seg = data_seg(def);
}

template<variants V>
u16 core<V>::read_rm16() {
#if defined(PC_MEMORY_TIMING)
    return memory_timing_call(phys(d.ea_seg, d.ea_off), d.ea_is_reg ? 0 : 2, false, [&]() -> u16 {
#endif

    if (d.ea_is_reg) return *reg16[d.modrm & 7];
    span_chk(d.ea_seg, d.ea_off, 2);
    const u32 lin = phys(d.ea_seg, d.ea_off);
#if defined(PC_CI_RUNTIME_PROFILES)
    note_read_span(lin, 2);
#endif
    if (one_page(lin, d.ea_off, 2)) {
#if !defined(PC_CI_RAW_ONLY)
        if (software_mmu_active()) {
            if (const u8 *r = software_mmu_at(lin, 2, false))
                return static_cast<u16>(r[0] | (r[1] << 8));
        } else if (const u8 *r = host_mmu_read_at(lin, 2)) {
            return static_cast<u16>(r[0] | (r[1] << 8));
        }
#else
        const prepared_host_access prepared = prepare_host_access(lin, 2, false);
        if (const u8 *r = prepared.host)
            return static_cast<u16>(r[0] | (r[1] << 8));
#endif
        const u32 p =
#if defined(PC_CI_RAW_ONLY)
            prepared.translated ? prepared.physical :
#endif
            xlate(lin, false);
        d.rm_phys_size = 2;
        d.rm_lin = lin;
        d.rm_phys = p;
        if (const u8 *r = ram_at(p, 2)) return static_cast<u16>(r[0] | (r[1] << 8));
        return phys_r16(p);
    }
    return rd16(d.ea_seg, d.ea_off);

#if defined(PC_MEMORY_TIMING)
    });
#endif
}

template<variants V>
u8 core<V>::read_rm8() {
#if defined(PC_MEMORY_TIMING)
    return memory_timing_call(phys(d.ea_seg, d.ea_off), d.ea_is_reg ? 0 : 1, false, [&]() -> u8 {
#endif

    if (d.ea_is_reg) return *reg8[d.modrm & 7];
    span_chk(d.ea_seg, d.ea_off, 1);
    const u32 lin = phys(d.ea_seg, d.ea_off);
#if !defined(PC_CI_RAW_ONLY)
    if (software_mmu_active()) {
        if (const u8 *r = software_mmu_at(lin, 1, false)) return *r;
    } else if (const u8 *r = host_mmu_read_at(lin, 1)) return *r;
#else
    const prepared_host_access prepared = prepare_host_access(lin, 1, false);
    if (prepared.host) return *prepared.host;
#endif
    const u32 p =
#if defined(PC_CI_RAW_ONLY)
        prepared.translated ? prepared.physical :
#endif
        xlate(lin, false);
    d.rm_phys_size = 1;
    d.rm_lin = lin;
    d.rm_phys = p;
    if (const u8 *r = ram_at(p, 1)) return *r;
    return call_out(read8, p);

#if defined(PC_MEMORY_TIMING)
    });
#endif
}

template<variants V>
u32 core<V>::read_rm32() {
#if defined(PC_MEMORY_TIMING)
    return memory_timing_call(phys(d.ea_seg, d.ea_off), d.ea_is_reg ? 0 : 4, false, [&]() -> u32 {
#endif

    if (d.ea_is_reg) return *reg32[d.modrm & 7];
    span_chk(d.ea_seg, d.ea_off, 4);
    const u32 lin = phys(d.ea_seg, d.ea_off);
#if defined(PC_CI_RUNTIME_PROFILES)
    note_read_span(lin, 4);
#endif
    if (one_page(lin, d.ea_off, 4)) {
#if !defined(PC_CI_RAW_ONLY)
        if (software_mmu_active()) {
            if (const u8 *r = software_mmu_at(lin, 4, false))
                return r[0] | (r[1] << 8) | (r[2] << 16) |
                       (static_cast<u32>(r[3]) << 24);
        } else if (const u8 *r = host_mmu_read_at(lin, 4)) {
            return r[0] | (r[1] << 8) | (r[2] << 16) |
                   (static_cast<u32>(r[3]) << 24);
        }
#else
        const prepared_host_access prepared = prepare_host_access(lin, 4, false);
        if (const u8 *r = prepared.host)
            return r[0] | (r[1] << 8) | (r[2] << 16) |
                   (static_cast<u32>(r[3]) << 24);
#endif
        const u32 p =
#if defined(PC_CI_RAW_ONLY)
            prepared.translated ? prepared.physical :
#endif
            xlate(lin, false);
        d.rm_phys_size = 4;
        d.rm_lin = lin;
        d.rm_phys = p;
        if (const u8 *r = ram_at(p, 4))
            return r[0] | (r[1] << 8) | (r[2] << 16) | (static_cast<u32>(r[3]) << 24);
        return phys_r32(p);
    }
    return rd32(d.ea_seg, d.ea_off);

#if defined(PC_MEMORY_TIMING)
    });
#endif
}

template<variants V>
void core<V>::write_rm32(u32 val) {
#if defined(PC_MEMORY_TIMING)
    return memory_timing_call(phys(d.ea_seg, d.ea_off), d.ea_is_reg ? 0 : 4, true, [&]() -> void {
#endif

    if (d.ea_is_reg) *reg32[d.modrm & 7] = val;
    else if (d.rm_phys_size == 4) {
        if (traits::isa386 && (regs.CR0 & 1) && !regs.F.VM && !segd[d.ea_seg].wr)
            fault_err(13, 0);
        const u32 p = reuse_xlate_for_write(d.rm_lin, d.rm_phys);
        note_code_write(p, 4);
        if (u8 *r = ram_at(p, 4)) {
            r[0] = static_cast<u8>(val);
            r[1] = static_cast<u8>(val >> 8);
            r[2] = static_cast<u8>(val >> 16);
            r[3] = static_cast<u8>(val >> 24);
        } else phys_w32(p, val);
        d.rm_phys_size = 0;
    } else wr32(d.ea_seg, d.ea_off, val);

#if defined(PC_MEMORY_TIMING)
    });
#endif
}

template<variants V>
void core<V>::write_rm16(u16 val) {
#if defined(PC_MEMORY_TIMING)
    return memory_timing_call(phys(d.ea_seg, d.ea_off), d.ea_is_reg ? 0 : 2, true, [&]() -> void {
#endif

    if (d.ea_is_reg) *reg16[d.modrm & 7] = val;
    else if (d.rm_phys_size == 2) {
        if (traits::isa386 && (regs.CR0 & 1) && !regs.F.VM && !segd[d.ea_seg].wr)
            fault_err(13, 0);
        const u32 p = reuse_xlate_for_write(d.rm_lin, d.rm_phys);
        note_code_write(p, 2);
        if (u8 *r = ram_at(p, 2)) {
            r[0] = static_cast<u8>(val);
            r[1] = static_cast<u8>(val >> 8);
        } else phys_w16(p, val);
        d.rm_phys_size = 0;
    } else wr16(d.ea_seg, d.ea_off, val);

#if defined(PC_MEMORY_TIMING)
    });
#endif
}

template<variants V>
void core<V>::write_rm8(u8 val) {
#if defined(PC_MEMORY_TIMING)
    return memory_timing_call(phys(d.ea_seg, d.ea_off), d.ea_is_reg ? 0 : 1, true, [&]() -> void {
#endif

    if (d.ea_is_reg) *reg8[d.modrm & 7] = val;
    else if (d.rm_phys_size == 1) {
        if (traits::isa386 && (regs.CR0 & 1) && !regs.F.VM && !segd[d.ea_seg].wr)
            fault_err(13, 0);
        const u32 p = reuse_xlate_for_write(d.rm_lin, d.rm_phys);
        note_code_write(p, 1);
        if (u8 *r = ram_at(p, 1)) *r = val;
        else call_out(write8, p, val);
        d.rm_phys_size = 0;
    } else wr8(d.ea_seg, d.ea_off, val);

#if defined(PC_MEMORY_TIMING)
    });
#endif
}

// 286: #GP(13) at the stack boundary. 386: the access itself crosses the SS limit and vectors
// to #SS(12). Stack width follows SS.B: a 32-bit stack (B=1) uses full ESP for both the
// pointer arithmetic and the access offset; a 16-bit stack wraps within SP.
template<variants V>
void core<V>::push16(u16 val) {
    cached_push16<false>(val);
}

template<variants V>
template<bool GuardedFlatHost>
void core<V>::cached_push16(u16 val) {
    if (traits::word_ffff_gp && regs.SP == 1) fault(13);
    if constexpr (GuardedFlatHost) {
        const u32 next_esp = regs.ESP - 2;
        cached_write<u16, true, false, true, true>(SEG_SS, next_esp, val);
        regs.ESP = next_esp;
        return;
    }
    if (traits::isa386 && segd[SEG_SS].db) {
        const u32 next_esp = regs.ESP - 2;
        wr16s(next_esp, val);
        regs.ESP = next_esp;
    } else {
        const u16 next_sp = regs.SP - 2;
        wr16(SEG_SS, next_sp, val);
        regs.SP = next_sp;
    }
}

template<variants V>
void core<V>::push32(u32 val) {
    cached_push32<false>(val);
}

template<variants V>
template<bool GuardedFlatHost, bool GuardedEdHost>
void core<V>::cached_push32(u32 val) {
    static_assert(!(GuardedFlatHost && GuardedEdHost));
    if (traits::word_ffff_gp && (regs.SP == 1 || regs.SP == 3)) fault(13);
    if constexpr (GuardedFlatHost) {
        const u32 next_esp = regs.ESP - 4;
        cached_write<u32, true, false, true, true>(SEG_SS, next_esp, val);
        regs.ESP = next_esp;
        return;
    }
    if constexpr (GuardedEdHost) {
        const u32 next_esp = regs.ESP - 4;
        cached_write<u32, false, true, true, true>(SEG_SS, next_esp, val);
        regs.ESP = next_esp;
        return;
    }
    if (traits::isa386 && segd[SEG_SS].db) {
        const u32 next_esp = regs.ESP - 4;
        wr32s(next_esp, val);
        regs.ESP = next_esp;
    } else {
        const u16 next_sp = regs.SP - 4;
        wr32(SEG_SS, next_sp, val);
        regs.SP = next_sp;
    }
}

template<variants V>
u32 core<V>::pop32() {
    return cached_pop32<false>();
}

template<variants V>
template<bool GuardedFlatHost>
u32 core<V>::cached_pop32() {
    if (traits::word_ffff_gp && regs.SP >= 0xFFFD) fault(13);
    if constexpr (GuardedFlatHost) {
        const u32 v = cached_read<u32, true, false, true, true>(SEG_SS, regs.ESP);
        regs.ESP += 4;
        return v;
    }
    if (traits::isa386 && segd[SEG_SS].db) {
        u32 v = rd32s(regs.ESP);
        regs.ESP += 4;
        return v;
    }
    u32 v = rd32(SEG_SS, regs.SP);
    regs.SP += 4;
    return v;
}

template<variants V>
u16 core<V>::pop16() {
    return cached_pop16<false>();
}

template<variants V>
template<bool GuardedFlatHost>
u16 core<V>::cached_pop16() {
    if (traits::word_ffff_gp && regs.SP == 0xFFFF) fault(13);
    if constexpr (GuardedFlatHost) {
        const u16 v = cached_read<u16, true, false, true, true>(SEG_SS, regs.ESP);
        regs.ESP += 2;
        return v;
    }
    if (traits::isa386 && segd[SEG_SS].db) {
        u16 v = rd16s(regs.ESP);
        regs.ESP += 2;
        return v;
    }
    u16 v = rd16(SEG_SS, regs.SP);
    regs.SP += 2;
    return v;
}
