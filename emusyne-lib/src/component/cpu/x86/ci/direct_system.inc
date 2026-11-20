template<variants V>
template<u16 Code, bool Osize32, bool Memory, u8 Subop, u8 Guard>
X86_PRESERVE_NONE void core<V>::cached_system(core *cpu, decoded_cell *cell) {
    constexpr bool io = (Code >= 0xE4 && Code <= 0xE7) || (Code >= 0xEC && Code <= 0xEF);
    constexpr bool divider = Code == 0xF6 || Code == 0xF7;
    constexpr bool advances_before_service = io || Code == 0x122 ||
                                            (Code == 0x101 && Subop == 7);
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
    auto fault = [&](u32 vector) __attribute__((always_inline)) {
        cpu->prepare_direct_ci_exception(*cell);
        cpu->fault(vector);
    };
    auto require_cpl0 = [&]() __attribute__((always_inline)) {
        if ((cpu->regs.CR0 & 1) && cpu->cpl() != 0) [[unlikely]] fault(13);
    };
    const auto &ea = cell->ea;
    const u32 segment = cell->seg_override < 0 ? static_cast<u32>(ea.default_seg) :
                                                static_cast<u32>(cell->seg_override);
    auto ea_offset = [&]() __attribute__((always_inline)) {
        u32 off = static_cast<u32>(ea.displacement);
        if (ea.base != 0xFF) off += ci_scalar_reg<u32>(cpu->regs, ea.base);
        if (ea.index != 0xFF) off += ci_scalar_reg<u32>(cpu->regs, ea.index) << ea.scale;
        return cell->asize32 ? off : off & 0xFFFF;
    };
    // A later part of one operand: the address size truncates only the EA.
    auto next_offset = [&](u32 off, u32 n) __attribute__((always_inline)) {
        return cpu->succ(off, n);
    };
    auto read = [&]<typename M>(u32 off) __attribute__((always_inline)) -> M {
        return cpu->template direct_cell_read<M, Guard, false, false>(*cell, segment, off, prepared);
    };
    auto write = [&]<typename M>(u32 off, M value) __attribute__((always_inline)) {
        cpu->template direct_cell_write<M, Guard, false>(*cell, segment, off, value, prepared);
    };
    auto read_rm = [&]<typename M>() __attribute__((always_inline)) -> M {
        if constexpr (Memory) return read.template operator()<M>(ea_offset());
        else return ci_scalar_reg<M>(cpu->regs, cell->modrm & 7);
    };
    auto write_rm = [&]<typename M>(M value) __attribute__((always_inline)) {
        if constexpr (Memory) write(ea_offset(), value);
        else ci_scalar_reg<M>(cpu->regs, cell->modrm & 7, value);
    };

    if constexpr (divider) {
        using M = std::conditional_t<Code == 0xF6, u8, T>;
        const M divisor = read_rm.template operator()<M>();
        if constexpr (sizeof(M) == 4) cpu->template div386_32_impl<true>(Subop == 7, divisor, cell);
        else cpu->template div286_impl<true>(sizeof(M) == 2, Subop == 7, divisor, cell);
    } else if constexpr (Code == 0xD4) {
        const u8 divisor = cell->immediate0;
        if (!divisor) [[unlikely]] { // #DE keeps the pre-instruction flags
            cpu->prepare_direct_ci_exception(*cell);
            cpu->fault_keep_flags(0);
        }
        cpu->regs.AH = cpu->regs.AL / divisor;
        cpu->regs.AL %= divisor;
        cpu->szp8(cpu->regs.AL);
        cpu->regs.F.OF = cpu->regs.F.AF = cpu->regs.F.CF = 0;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->write(FP_ALL, flag_producer::mul_div);
#endif

    } else if constexpr (Code == 0x62) {
        if constexpr (!Memory) fault(6);
        else {
            using S = std::make_signed_t<T>;
            const S index = ci_scalar_reg<T>(cpu->regs, (cell->modrm >> 3) & 7);
            const u32 off = ea_offset();
            const S lower = read.template operator()<T>(off);
            const S upper = read.template operator()<T>(next_offset(off, sizeof(T)));
            if (index < lower || index > upper) [[unlikely]] fault(5);
        }
    } else if constexpr (Code == 0x63) {
        if (!(cpu->regs.CR0 & 1) || cpu->regs.F.VM) [[unlikely]] fault(6);
        // A destination in a segment that is not writable is #GP(0) even when the RPL is not
        // raised.
        if constexpr (Memory) {
            if (!cpu->segd[segment].wr) [[unlikely]] fault(13);
        }
        const u16 dest = read_rm.template operator()<u16>();
        const u16 source = ci_scalar_reg<u16>(cpu->regs, (cell->modrm >> 3) & 7);
        const bool change = (dest & 3) < (source & 3);
        if (change) write_rm(static_cast<u16>((dest & ~3u) | (source & 3)));
        cpu->regs.F.ZF = change;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->write(FP_ZF, flag_producer::logic_test);
#endif

    } else if constexpr (Code == 0xD7) {
        u32 off = cpu->regs.EBX + cpu->regs.AL;
        if (!cell->asize32) off &= 0xFFFF;
        cpu->regs.AL = read.template operator()<u8>(off);
    } else if constexpr (Code == 0xFA || Code == 0xFB) {
        if (!cpu->iopl_ok()) [[unlikely]] fault(13);
        cpu->regs.F.IF = Code == 0xFB;
        if constexpr (Code == 0xFB) cpu->interrupt_inhibit = true;
    } else if constexpr (Code == 0xF4) {
        require_cpl0();
        cpu->halted = true;
    } else if constexpr (Code == 0x106 || Code == 0x108 || Code == 0x109) {
        require_cpl0();
        if constexpr (Code == 0x106) {
            cpu->regs.CR0 &= ~8u;
            cpu->native_mask_refresh();
        }
    } else if constexpr (Code == 0x131) {
        if ((cpu->regs.CR4 & 4) && (cpu->regs.CR0 & 1) && cpu->cpl() != 0) [[unlikely]] fault(13);
        const u64 tsc = cpu->ci_timestamp(cell) + cpu->tsc_offset;
        cpu->regs.EAX = tsc;
        cpu->regs.EDX = tsc >> 32;
    } else if constexpr (Code == 0x1A2) {
        cpu->template cpuid_impl<true>(cpu);
    } else if constexpr (Code == 0x120 || Code == 0x122) {
        const u32 n = (cell->modrm >> 3) & 7;
        u32 *cr = n == 0 ? &cpu->regs.CR0 : n == 2 ? &cpu->regs.CR2 :
                  n == 3                               ? &cpu->regs.CR3 : n == 4                               ? &cpu->regs.CR4 : nullptr;
        if (!cr) [[unlikely]] fault(6);
        require_cpl0();
        if constexpr (Code == 0x120) ci_scalar_reg<u32>(cpu->regs, cell->modrm & 7, *cr);
        else {
            u32 value = ci_scalar_reg<u32>(cpu->regs, cell->modrm & 7);
            if (n == 0) {
                value &= traits::cr0_mask;
                if ((value & 0x80000000u) && !(value & 1)) [[unlikely]] fault(13);
            } else if (n == 3) value &= 0xFFFFF000u;
            cpu->advance_decoded_eip(cell->length);
            if (n == 0) cpu->write_cr0(value);
            else if (n == 3) cpu->write_cr3(value);
            else if (n == 4) cpu->write_cr4(value);
            else *cr = value;
        }
    } else if constexpr (Code == 0x121 || Code == 0x123) {
        require_cpl0();
        const u32 n = (cell->modrm >> 3) & 7;
        u32 *dr = n == 0 ? &cpu->regs.DR0 : n == 1 ? &cpu->regs.DR1 :
                  n == 2                               ? &cpu->regs.DR2 : n == 3                               ? &cpu->regs.DR3 :
                  n == 4 || n == 6                     ? &cpu->regs.DR6 : &cpu->regs.DR7;
        if constexpr (Code == 0x121) ci_scalar_reg<u32>(cpu->regs, cell->modrm & 7, *dr);
        else {
            const u32 value = ci_scalar_reg<u32>(cpu->regs, cell->modrm & 7);
            if ((n == 5 || n == 7) && (value & 0xFFu))
                X86_UNEMULATED("DR7=%08x arms a hardware breakpoint, but this core never "
                               "compares addresses against DR0-DR3: it will never fire", value);
            *dr = value;
        }
    } else if constexpr (Code == 0x101) {
        if constexpr (Subop < 4 || Subop == 7) {
            if constexpr (!Memory) fault(6);
        }
        if constexpr (Subop == 2 || Subop == 3 || Subop == 6 || Subop == 7) require_cpl0();
        if constexpr (Subop < 2 && Memory) {
            const auto &table = Subop == 0 ? cpu->regs.GDTR : cpu->regs.IDTR;
            const u32 off = ea_offset();
            // SGDT: the limit word, then the base dword, DEST[16:47] = base.
            write(off, static_cast<u16>(table.limit));
            write(next_offset(off, 2), table.base);
        } else if constexpr ((Subop == 2 || Subop == 3) && Memory) {
            const u32 off = ea_offset();
            // The whole 48-bit operand, a word then a dword; o16 keeps 24 base bits.
            const u16 limit = read.template operator()<u16>(off);
            u32 base = read.template operator()<u32>(next_offset(off, 2));
            if constexpr (!Osize32) base &= 0x00FFFFFFu;
            auto &table = Subop == 2 ? cpu->regs.GDTR : cpu->regs.IDTR;
            table.limit = limit;
            table.base = base;
        } else if constexpr (Subop == 4) {
            if constexpr (!Memory && Osize32) write_rm(cpu->regs.CR0);
            else write_rm(static_cast<u16>(cpu->regs.CR0));
        } else if constexpr (Subop == 6) {
            const u16 value = read_rm.template operator()<u16>();
            cpu->regs.CR0 = (cpu->regs.CR0 & ~0xEu) | (value & 0xF) | (cpu->regs.CR0 & 1);
            cpu->native_mask_refresh();
        } else if constexpr (Subop == 7 && Memory) {
            const u32 linear = cpu->phys(segment, ea_offset());
            cpu->advance_decoded_eip(cell->length);
            cpu->invalidate_tlb(linear);
        } else if constexpr (Subop == 5) fault(6);
    } else if constexpr (io) {
        using M = std::conditional_t<(Code & 1) == 0, u8, T>;
        const u16 port = Code < 0xEC ? static_cast<u8>(cell->immediate0) : cpu->regs.DX;
        if ((cpu->regs.CR0 & 1) && (cpu->regs.F.VM || cpu->cpl() > cpu->regs.F.IOPL)) [[unlikely]] {
            // The TSS permission bitmap walk can itself #PF.
            cpu->prepare_direct_ci_exception(*cell);
            prepared = true;
            if (!cpu->io_permitted(port, sizeof(M))) cpu->fault(13);
        }
        cpu->advance_decoded_eip(cell->length);
#if (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG) || (defined(XBOX_BOOT_DIAG) && XBOX_BOOT_DIAG)
        cpu->executing_cell = cell;
#endif
        const u32 published = cpu->publish_call_out_clock(cell);
        if constexpr ((Code & 2) == 0) {
            M value;
            if constexpr (sizeof(M) == 1) value = cpu->io_r8(port);
            else if constexpr (sizeof(M) == 2) value = cpu->io_r16(port);
            else value = cpu->io_r32(port);
            ci_scalar_reg<M>(cpu->regs, 0, value);
        } else {
            const M value = ci_scalar_reg<M>(cpu->regs, 0);
            if constexpr (sizeof(M) == 1) cpu->io_w8(port, value);
            else if constexpr (sizeof(M) == 2) cpu->io_w16(port, value);
            else cpu->io_w32(port, value);
        }
        cpu->retract_call_out_clock(published);
#if (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG) || (defined(XBOX_BOOT_DIAG) && XBOX_BOOT_DIAG)
        cpu->executing_cell = nullptr;
#endif
    } else static_assert(Code == 0, "unhandled direct system operation");

    if (prepared || (advances_before_service && cpu->virtual_end())) [[unlikely]] {
        if (!prepared) {
            const u32 retired_eip = cpu->regs.EIP;
            const bool service_end = cpu->virtual_end();
            cpu->regs.EIP = entry_eip;
            cpu->prepare_direct_ci_exception(*cell);
            cpu->regs.EIP = retired_eip;
            cpu->virtual_end() = service_end;
        }
        if (cpu->finish_direct_ci_memory(*cell, true, !advances_before_service)) return;
    } else {
        if constexpr (!advances_before_service) cpu->advance_decoded_eip(cell->length);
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
typename core<V>::cached_insfunc core<V>::select_direct_system(decoded_cell_build &cell) {
#if defined(PC_CI_RAW_ONLY)
    constexpr bool stores = Code == 0x63 || (Code == 0x101 && (Subop < 2 || Subop == 4));
    constexpr bool reads = Code != 0x101 || Subop == 2 || Subop == 3 || Subop == 6;
    if constexpr (ci_fault::raw_sites_available && (Memory || Code == 0xD7)) {
        const u32 seg = cell.seg_override < 0 ? static_cast<u32>(cell.ea.default_seg) :
                                               static_cast<u32>(cell.seg_override);
        if (add_ci_flat_host_mmu_guard(cell, reads ? 1u << seg : 0, stores ? 1u << seg : 0))
            return &core::template cached_system<Code, Osize32, Memory, Subop, 1>;
    }
#endif
    return &core::template cached_system<Code, Osize32, Memory, Subop, 0>;
}

template<variants V>
typename core<V>::cached_insfunc core<V>::resolve_system_exec(decoded_cell_build &cell) {
    if constexpr (!(traits::timing_p5 || traits::timing_p6)) return nullptr;
    else {
        if (cell.has_lock) return nullptr;
#define CI_SYSTEM(op) case op: return cell.osize32 ? select_direct_system<op, true, false, 0>(cell) : \
                                                   select_direct_system<op, false, false, 0>(cell)
#define CI_SYSTEM_RM(op, sub) \
    if (cell.osize32) return cell.ea.is_reg ? select_direct_system<op, true, false, sub>(cell) : \
                                            select_direct_system<op, true, true, sub>(cell); \
    return cell.ea.is_reg ? select_direct_system<op, false, false, sub>(cell) : \
                           select_direct_system<op, false, true, sub>(cell)
#define CI_SYSTEM_SUB(sub) case sub: { CI_SYSTEM_RM(0x101, sub); }
        const u16 code = cell.opcode == 0x0F ? 0x100u + cell.opcode2 : cell.opcode;
        switch (code) {
            case 0xD4:
                if (static_cast<u8>(cell.immediate0)) return nullptr;
                return select_direct_system<0xD4, false, false, 0>(cell);
            CI_SYSTEM(0xD7); CI_SYSTEM(0xFA); CI_SYSTEM(0xFB); CI_SYSTEM(0xF4);
            CI_SYSTEM(0xE4); CI_SYSTEM(0xE5); CI_SYSTEM(0xE6); CI_SYSTEM(0xE7);
            CI_SYSTEM(0xEC); CI_SYSTEM(0xED); CI_SYSTEM(0xEE); CI_SYSTEM(0xEF);
            CI_SYSTEM(0x106); CI_SYSTEM(0x108); CI_SYSTEM(0x109); CI_SYSTEM(0x131); CI_SYSTEM(0x1A2);
            // CR/DR ignore Mod bits; they never address memory.
            CI_SYSTEM(0x120); CI_SYSTEM(0x121); CI_SYSTEM(0x122); CI_SYSTEM(0x123);
            case 0x62: { CI_SYSTEM_RM(0x62, 0); }
            case 0x63: { CI_SYSTEM_RM(0x63, 0); }
            case 0xF6:
                if (cell.subop == 6) { CI_SYSTEM_RM(0xF6, 6); }
                if (cell.subop == 7) { CI_SYSTEM_RM(0xF6, 7); }
                return nullptr;
            case 0xF7:
                if (cell.subop == 6) { CI_SYSTEM_RM(0xF7, 6); }
                if (cell.subop == 7) { CI_SYSTEM_RM(0xF7, 7); }
                return nullptr;
            case 0x101:
                switch (cell.subop) {
                    CI_SYSTEM_SUB(0); CI_SYSTEM_SUB(1); CI_SYSTEM_SUB(2); CI_SYSTEM_SUB(3);
                    CI_SYSTEM_SUB(4); CI_SYSTEM_SUB(5); CI_SYSTEM_SUB(6); CI_SYSTEM_SUB(7);
                    default: return nullptr;
                }
            default: return nullptr;
        }
#undef CI_SYSTEM_SUB
#undef CI_SYSTEM_RM
#undef CI_SYSTEM
    }
}
