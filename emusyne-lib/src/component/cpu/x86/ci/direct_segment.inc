// Descriptor-table accesses are supervisor-linear, not accesses through the current CPL's view.
[[gnu::always_inline]] static u16 &ci_segment_selector(REGS &regs, u32 index) {
    switch (index) {
        case SEG_ES: return regs.ES; case SEG_CS: return regs.CS;
        case SEG_SS: return regs.SS; case SEG_DS: return regs.DS;
        case SEG_FS: return regs.FS; case SEG_GS: return regs.GS;
        default: __builtin_unreachable();
    }
}

template<variants V>
bool core<V>::direct_ci_descriptor_hit(u16 selector, u8 *bytes) {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (native_lockstep && bus_ptr == this) return false;
#endif
    const u32 base = selector & 4 ? regs.LDTR.base : regs.GDTR.base;
    const u32 linear = base + (selector & 0xFFF8u);
    if (u8 *host = software_mmu_at(linear, 8, false, nullptr, true)) {
        memcpy(bytes, host, 8);
        return true;
    }
    return false;
}

template<variants V>
void core<V>::direct_ci_load_segment(decoded_cell &cell, u32 index, u16 selector, bool &prepared) {
    // Do not treat an unchanged selector as an unchanged descriptor: qualify the live descriptor
    // and its Accessed bit on every load.
    if ((regs.CR0 & 1) && !regs.F.VM && index != SEG_SS && (selector & 0xFFFCu)) {
        const u32 limit = selector & 4 ? regs.LDTR.limit : regs.GDTR.limit;
        u8 bytes[8];
        if (static_cast<u32>(selector & 0xFFF8u) + 7 <= limit && direct_ci_descriptor_hit(selector, bytes)) {
            const u8 access = bytes[5];
            const bool code = access & 8, conforming = code && (access & 4);
            const u8 dpl = (access >> 5) & 3;
            if ((access & 0x91) == 0x91 && (!code || (access & 2)) &&
                (conforming || (dpl >= cpl() && dpl >= (selector & 3)))) {
                const SEGD next = descriptor_cache(selector, bytes);
                const auto capabilities = [](const SEGD &s) __attribute__((always_inline)) {
                    const bool ed = s.valid && s.ed && !s.base && s.db;
                    const bool ordinary = s.valid && !s.ed;
                    return u32(s.flat) | (u32(s.flat_write) << 1) | (static_cast<u32>(ed) << 2) |
                        (u32(ed && s.wr) << 3) | (static_cast<u32>(ordinary) << 4) |
                        (u32(ordinary && s.wr) << 5);
                };
                if (capabilities(next) == capabilities(segd[index])) {
                    segd[index] = next;
                    ci_segment_selector(regs, index) = selector;
                    return;
                }
            }
        }
    }
    prepare_direct_ci_exception(cell);
    prepared = true;
    set_seg(index, selector, true);
}

template<variants V>
template<u16 Code, bool Osize32, bool Memory, u8 Subop, u8 Guard>
X86_PRESERVE_NONE void core<V>::cached_segment(core *cpu, decoded_cell *cell) {
    constexpr bool push = Code == 0x06 || Code == 0x0E || Code == 0x16 || Code == 0x1E ||
                          Code == 0x1A0 || Code == 0x1A8;
    constexpr bool pop = Code == 0x07 || Code == 0x17 || Code == 0x1F ||
                         Code == 0x1A1 || Code == 0x1A9;
    constexpr bool pointer = Code == 0xC4 || Code == 0xC5 || Code == 0x1B2 ||
                             Code == 0x1B4 || Code == 0x1B5;
    using T = std::conditional_t<Osize32, u32, u16>;
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->begin_instruction();
#endif

#if defined(X86_SLOW_PROFILE)
    cpu->note_slow_ci(cell);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    cpu->note_ctrans_ci_cell(Code >= 0x100 ? 0x0F : Code);
#endif
    const u32 entry_eip = cpu->decoded_cell_eip(*cell);
    cpu->regs.EIP = entry_eip;
    bool prepared = false;
    auto prepare = [&]() __attribute__((always_inline)) {
        cpu->prepare_direct_ci_exception(*cell);
        prepared = true;
    };
    auto fault = [&](u32 vector) __attribute__((always_inline)) {
        prepare(); cpu->fault(vector);
    };
    auto fault_err = [&](u32 vector, u32 error) __attribute__((always_inline)) {
        prepare(); cpu->fault_err(vector, error);
    };
    const auto &ea = cell->ea;
    const u32 segment = cell->seg_override < 0 ? u32(ea.default_seg) : u32(cell->seg_override);
    auto ea_offset = [&]() __attribute__((always_inline)) {
        u32 off = static_cast<u32>(ea.displacement);
        if (ea.base != 0xFF) off += ci_scalar_reg<u32>(cpu->regs, ea.base);
        if (ea.index != 0xFF) off += ci_scalar_reg<u32>(cpu->regs, ea.index) << ea.scale;
        return cell->asize32 ? off : off & 0xFFFF;
    };
    auto read = [&]<typename M>(u32 off) __attribute__((always_inline)) -> M {
        return cpu->template direct_cell_read<M, Guard, false, false>(*cell, segment, off, prepared);
    };
    auto read_selector = [&]() __attribute__((always_inline)) -> u16 {
        if constexpr (Memory) return read.template operator()<u16>(ea_offset());
        else return ci_scalar_reg<u16>(cpu->regs, cell->modrm & 7);
    };
    auto write_rm = [&]<typename M>(M value) __attribute__((always_inline)) {
        if constexpr (Memory)
            cpu->template direct_cell_write<M, Guard, false>(*cell, segment, ea_offset(), value, prepared);
        else ci_scalar_reg<M>(cpu->regs, cell->modrm & 7, value);
    };
    auto descriptor = [&](u16 selector, u8 *bytes) __attribute__((always_inline)) {
        if (!cpu->direct_ci_descriptor_hit(selector, bytes)) [[unlikely]] {
            prepare(); cpu->read_desc(selector, bytes);
        }
    };
    if constexpr (push || pop) {
        constexpr u32 seg = Code < 0x100 ? (Code >> 3) & 3 : Code < 0x1A8 ? SEG_FS : SEG_GS;
        const bool ss32 = Guard != 0 || cpu->segd[SEG_SS].db;
        auto step = [&](u32 esp, i32 delta) __attribute__((always_inline)) {
            return ss32 ? esp + delta : (esp & 0xFFFF0000u) | static_cast<u16>(esp + delta);
        };
        if constexpr (push) {
            const u32 esp = step(cpu->regs.ESP, -static_cast<i32>(sizeof(T)));
            cpu->template direct_cell_write<T, Guard, true>(
                *cell, SEG_SS, ss32 ? esp : static_cast<u16>(esp), ci_segment_selector(cpu->regs, seg), prepared);
            cpu->regs.ESP = esp;
        } else {
            const u32 esp = cpu->regs.ESP;
            // Even o32 POP Sreg reads two bytes, then advances ESP by four.
            const u16 selector = cpu->template direct_cell_read<u16, Guard, true, true>(
                *cell, SEG_SS, ss32 ? esp : static_cast<u16>(esp), prepared);
            const u32 next_esp = step(esp, sizeof(T));
            cpu->direct_ci_load_segment(*cell, seg, selector, prepared);
            cpu->regs.ESP = next_esp;
            if constexpr (seg == SEG_SS) cpu->interrupt_inhibit = true;
        }
    } else if constexpr (Code == 0x8C || Code == 0x8E) {
        if constexpr (Subop >= 6 || (Code == 0x8E && Subop == SEG_CS)) fault(6);
        else if constexpr (Code == 0x8C) {
            if constexpr (!Memory && Osize32) write_rm(static_cast<u32>(ci_segment_selector(cpu->regs, Subop)));
            else write_rm(ci_segment_selector(cpu->regs, Subop));
        } else {
            cpu->direct_ci_load_segment(*cell, Subop, read_selector(), prepared);
            if constexpr (Subop == SEG_SS) cpu->interrupt_inhibit = true;
        }
    } else if constexpr (pointer) {
        if constexpr (!Memory) fault(6);
        else {
            const u32 off = ea_offset();
            const T value = read.template operator()<T>(off);
            // The address size truncates only the EA; the selector follows it.
            const u32 next = cpu->succ(off, sizeof(T));
            const u16 selector = read.template operator()<u16>(next);
            constexpr u32 seg = Code == 0xC4 ? SEG_ES : Code == 0xC5 ? SEG_DS :
                                Code == 0x1B2                                      ? SEG_SS : Code == 0x1B4                                      ? SEG_FS : SEG_GS;
            cpu->direct_ci_load_segment(*cell, seg, selector, prepared);
            ci_scalar_reg<T>(cpu->regs, (cell->modrm >> 3) & 7, value);
        }
    } else if constexpr (Code == 0x100) {
        if (!(cpu->regs.CR0 & 1) || cpu->regs.F.VM) [[unlikely]] fault(6);
        if constexpr (Subop < 2) {
            const u16 selector = Subop == 0 ? cpu->regs.LDTR.sel : cpu->regs.TR.sel;
            // P6 clears the high word of a 32-bit register destination, SDM SLDT/STR.
            if constexpr (traits::isa686 && Osize32 && !Memory) write_rm(u32{selector});
            else write_rm(selector);
        } else if constexpr (Subop == 2 || Subop == 3) {
            if (cpu->cpl() != 0) [[unlikely]] fault(13);
            const u16 selector = read_selector();
            auto &table = Subop == 2 ? cpu->regs.LDTR : cpu->regs.TR;
            if (!(selector & 0xFFF8u)) {
                if constexpr (Subop == 3) fault_err(13, 0);
                else { table.sel = selector; table.base = table.limit = 0; }
            } else {
                if ((selector & 4) || static_cast<u32>(selector & 0xFFF8u) + 7 > cpu->regs.GDTR.limit)
                    [[unlikely]] fault_err(13, selector & 0xFFFC);
                u8 bytes[8]; descriptor(selector, bytes);
                const u8 type = bytes[5] & 0x1F;
                const bool valid = Subop == 2 ? type == 2 : type == 1 || type == 9;
                if (!valid) [[unlikely]] fault_err(13, selector & 0xFFFC);
                if (!(bytes[5] & 0x80)) [[unlikely]] fault_err(11, selector & 0xFFFC);
                const SEGD cache = cpu->descriptor_cache(selector, bytes);
                if constexpr (Subop == 3) { prepare(); cpu->tss_set_busy(selector, true); }
                table.sel = selector; table.base = cache.base; table.limit = cache.limit;
            }
        } else if constexpr (Subop == 4 || Subop == 5) {
            const u16 selector = read_selector();
            bool result = false;
            if (selector & 0xFFF8u) {
                u8 bytes[8]; descriptor(selector, bytes);
                const u8 access = bytes[5], dpl = (access >> 5) & 3;
                const bool code = access & 8, conforming = code && (access & 4);
                if ((access & 0x90) == 0x90 &&
                    (conforming || (dpl >= cpu->cpl() && dpl >= (selector & 3))))
                    result = Subop == 4 ? !code || (access & 2) : !code && (access & 2);
            }
            cpu->regs.F.ZF = result;
#if defined(PC_CI_RUNTIME_PROFILES)
            if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->write(FP_ZF, flag_producer::logic_test);
#endif

        } else fault(6);
    } else if constexpr (Code == 0x102 || Code == 0x103) {
        if (!(cpu->regs.CR0 & 1) || cpu->regs.F.VM) [[unlikely]] fault(6);
        const u16 selector = read_selector();
        const u32 limit = selector & 4 ? cpu->regs.LDTR.limit : cpu->regs.GDTR.limit;
        bool valid = (selector & 0xFFFCu) && static_cast<u32>(selector & 0xFFF8u) + 7 <= limit;
        u8 bytes[8]{};
        if (valid) {
            descriptor(selector, bytes);
            const u8 type = bytes[5] & 0x1F, dpl = (bytes[5] >> 5) & 3;
            valid = (type & 0x1C) == 0x1C || (dpl >= cpu->cpl() && dpl >= (selector & 3));
            if constexpr (Code == 0x102) {
                const u8 system = type & 15;
                valid &= (type & 16) || (system != 0 && system != 8 && system != 10 && system != 13);
            } else {
                constexpr u32 invalid = (1u << 0) | (1u << 4) | (1u << 5) | (1u << 6) | (1u << 7) | (1u << 8) |
                    (1u << 10) | (1u << 12) | (1u << 13) | (1u << 14) | (1u << 15);
                valid &= !(invalid & (1u << type));
            }
        }
        if (valid) {
            const u32 value = Code == 0x102 ? (static_cast<u32>(bytes[5]) << 8) | (static_cast<u32>(bytes[6]) << 16) :
                                            cpu->descriptor_cache(selector, bytes).limit;
            ci_scalar_reg<T>(cpu->regs, (cell->modrm >> 3) & 7, value);
        }
        cpu->regs.F.ZF = valid;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->write(FP_ZF, flag_producer::logic_test);
#endif

    } else static_assert(Code == 0, "unhandled direct segment operation");

    if (prepared) [[unlikely]] {
        if (cpu->finish_direct_ci_memory(*cell, prepared)) return;
    } else {
        cpu->advance_decoded_eip(cell->length);
#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_MEMORY_TIMING)
        cpu->note_ci_profile_retire(cell->opcode, cell->opcode2);
#endif

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (cpu->ci_watch_active) [[unlikely]]
            cpu->ci_value_watch(cell, entry_eip);
#endif
    }
    decoded_cell *next = cell + 1;
    [[clang::musttail]] return X86_CI_CELL_TARGET(cpu, next)(cpu, next);
}

template<variants V>
template<u16 Code, bool Osize32, bool Memory, u8 Subop>
typename core<V>::cached_insfunc core<V>::select_direct_segment(decoded_cell_build &cell) {
#if defined(PC_CI_RAW_ONLY)
    constexpr bool push = Code == 0x06 || Code == 0x0E || Code == 0x16 || Code == 0x1E ||
                          Code == 0x1A0 || Code == 0x1A8;
    constexpr bool pop = Code == 0x07 || Code == 0x17 || Code == 0x1F ||
                         Code == 0x1A1 || Code == 0x1A9;
    constexpr bool write = Code == 0x8C || (Code == 0x100 && Subop < 2);
    if constexpr (ci_fault::raw_sites_available && (Memory || push || pop)) {
        const u32 seg = push || pop ? static_cast<u32>(SEG_SS) : cell.seg_override < 0 ?
                        u32(cell.ea.default_seg) : u32(cell.seg_override);
        if (add_ci_flat_host_mmu_guard(cell, push || write ? 0 : 1u << seg,
                                      push || write ? 1u << seg : 0, push || pop ? NSM_SS32 : 0))
            return &core::template cached_segment<Code, Osize32, Memory, Subop, 1>;
    }
#endif
    return &core::template cached_segment<Code, Osize32, Memory, Subop, 0>;
}

template<variants V>
typename core<V>::cached_insfunc core<V>::resolve_segment_exec(decoded_cell_build &cell) {
    if constexpr (!(traits::timing_p5 || traits::timing_p6)) return nullptr;
    else {
        if (cell.has_lock) return nullptr;
#define CI_SEG(op) case op: return cell.osize32 ? select_direct_segment<op, true, false, 0>(cell) : \
                                                select_direct_segment<op, false, false, 0>(cell)
#define CI_SEG_RM(op, sub) \
    if (cell.osize32) return cell.ea.is_reg ? select_direct_segment<op, true, false, sub>(cell) : \
                                            select_direct_segment<op, true, true, sub>(cell); \
    return cell.ea.is_reg ? select_direct_segment<op, false, false, sub>(cell) : \
                           select_direct_segment<op, false, true, sub>(cell)
#define CI_SEG_SUB(op, sub) case sub: { CI_SEG_RM(op, sub); }
#define CI_SEG_GROUP(op) case op: switch (cell.subop) { \
    CI_SEG_SUB(op, 0); CI_SEG_SUB(op, 1); CI_SEG_SUB(op, 2); CI_SEG_SUB(op, 3); \
    CI_SEG_SUB(op, 4); CI_SEG_SUB(op, 5); CI_SEG_SUB(op, 6); CI_SEG_SUB(op, 7); \
    default: return nullptr; }
        const u16 code = cell.opcode == 0x0F ? 0x100u + cell.opcode2 : cell.opcode;
        switch (code) {
            CI_SEG(0x06); CI_SEG(0x07); CI_SEG(0x0E); CI_SEG(0x16); CI_SEG(0x17);
            CI_SEG(0x1E); CI_SEG(0x1F); CI_SEG(0x1A0); CI_SEG(0x1A1); CI_SEG(0x1A8); CI_SEG(0x1A9);
            CI_SEG_GROUP(0x8C); CI_SEG_GROUP(0x8E); CI_SEG_GROUP(0x100);
            case 0xC4: { CI_SEG_RM(0xC4, 0); } case 0xC5: { CI_SEG_RM(0xC5, 0); }
            case 0x1B2: { CI_SEG_RM(0x1B2, 0); } case 0x1B4: { CI_SEG_RM(0x1B4, 0); }
            case 0x1B5: { CI_SEG_RM(0x1B5, 0); }
            case 0x102: { CI_SEG_RM(0x102, 0); } case 0x103: { CI_SEG_RM(0x103, 0); }
            default: return nullptr;
        }
#undef CI_SEG_GROUP
#undef CI_SEG_SUB
#undef CI_SEG_RM
#undef CI_SEG
    }
}
