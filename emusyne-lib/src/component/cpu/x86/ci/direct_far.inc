template<variants V> template<i32 FixedOsize>
bool core<V>::far_access<FixedOsize>::osize32() const {
    if constexpr (FixedOsize < 0) return cpu->d.osize32;
    else return FixedOsize != 0;
}

template<variants V> template<i32 FixedOsize>
u32 core<V>::far_access<FixedOsize>::return_pc() const {
    if constexpr (FixedOsize < 0) return u32(cpu->d.start_IP) + cpu->d.fetched;
    else return cpu->regs.EIP + cell->length;
}

template<variants V> template<i32 FixedOsize>
void core<V>::far_access<FixedOsize>::prepare() {
    if constexpr (FixedOsize >= 0) {
        if (!prepared) {
            cpu->prepare_direct_ci_exception(*cell);
            prepared = true;
        }
    }
}

template<variants V> template<i32 FixedOsize>
void core<V>::far_access<FixedOsize>::before_commit(bool nonflat) {
    if constexpr (FixedOsize >= 0) {
        if (nonflat) [[unlikely]]
            prepare();
    }
}

template<variants V> template<i32 FixedOsize>
void core<V>::far_access<FixedOsize>::charge(u32 cycles) {
    if constexpr (FixedOsize < 0) cpu->d.cyc += cycles;
}

template<variants V> template<i32 FixedOsize>
void core<V>::far_access<FixedOsize>::fault(u32 vector) {
    prepare(); cpu->fault(vector);
}

template<variants V> template<i32 FixedOsize>
void core<V>::far_access<FixedOsize>::fault_err(u32 vector, u32 error) {
    prepare(); cpu->fault_err(vector, error);
}

template<variants V> template<i32 FixedOsize>
void core<V>::far_access<FixedOsize>::descriptor(u16 selector, u8 *bytes) {
    if constexpr (FixedOsize >= 0) {
        if (cpu->direct_ci_descriptor_hit(selector, bytes)) return;
        prepare();
    }
    cpu->read_desc(selector, bytes);
}

template<variants V> template<i32 FixedOsize>
void core<V>::far_access<FixedOsize>::descriptor_checked(u16 selector, u8 *bytes, u8 vector) {
    const u32 limit = selector & 4 ? cpu->regs.LDTR.limit : cpu->regs.GDTR.limit;
    if (static_cast<u32>(selector & 0xFFF8u) + 7 > limit) fault_err(vector, selector & 0xFFFC);
    descriptor(selector, bytes);
}

template<variants V> template<i32 FixedOsize>
void core<V>::far_access<FixedOsize>::accessed(u16 selector, const u8 *bytes) {
    accessed(selector, bytes[5]);
}

template<variants V> template<i32 FixedOsize>
void core<V>::far_access<FixedOsize>::accessed(u16 selector, u8 access) {
    if (!(access & 0x10) || (access & 1)) return;
    prepare(); cpu->mark_accessed(selector, access);
}

template<variants V> template<i32 FixedOsize>
void core<V>::far_access<FixedOsize>::task(u16 selector, u8 source, u32 ret) {
    prepare(); cpu->task_switch(selector, source, ret);
}

template<variants V> template<i32 FixedOsize> template<typename T>
T core<V>::far_access<FixedOsize>::pop(const SEGD &ss, u32 &esp) {
    if constexpr (FixedOsize < 0) return cpu->template staged_stack_pop<T>(ss, esp);
    else {
        const u32 off = ss.db ? esp : static_cast<u16>(esp);
        const T value = cpu->template direct_cell_read<T, 0, true, true>(
            *cell, SEG_SS, off, prepared);
        esp = ss.db ? esp + sizeof(T) : (esp & 0xFFFF0000u) | static_cast<u16>(esp + sizeof(T));
        return value;
    }
}

template<variants V> template<i32 FixedOsize> template<bool Current, typename T>
void core<V>::far_access<FixedOsize>::push(const SEGD &ss, u32 &esp, T value) {
    if constexpr (FixedOsize >= 0 && Current && ci_fault::raw_sites_available) {
        const u32 off = ss.db ? esp - sizeof(T) : static_cast<u16>(esp - sizeof(T));
        if (cpu->direct_ci_raw_eligible(*cell, SEG_SS, true)) [[likely]] {
#if X86_CI_RAW_SITES
            ci_fault::store<T>(cpu, cell, cpu->host_mmu_raw_write_at(off), value);
            esp = ss.db ? off : (esp & 0xFFFF0000u) | static_cast<u16>(off);
            return;
#endif
        }
    }
    prepare(); cpu->staged_stack_push(ss, esp, value);
}

// `code` is the opcode, or 0x1FF3/0x1FF5 for FF /3 and /5.
template<variants V>
void core<V>::far_service(const decoded_cell &cell, u16 code, u32 target, u16 selector) {
    far_access<-1> access{this};
    const u32 entry_eip = regs.EIP;
    switch (code) {
        case 0x9A: case 0xEA: case 0x1FF3: case 0x1FF5: {
            const bool call = code == 0x9A || code == 0x1FF3;
            if (code == 0x9A || code == 0xEA) {
                target = cell.osize32 ? cell.immediate0 : u16(cell.immediate0);
                selector = u16(cell.ea.displacement);
            }
            const u32 next = segd[SEG_CS].db ? entry_eip + cell.length :
                (entry_eip & 0xFFFF0000u) | u16(entry_eip + cell.length);
            far_transfer_body(access, selector, target, call,
                              code >= 0x1FF3 ? next : access.return_pc());
            break;
        }
        case 0xCA: case 0xCB:
            ret_far_body(access, code == 0xCA ? u16(cell.immediate0) : 0, code == 0xCB);
            break;
        case 0xCF:
            iret_body(access);
            request_pending_interrupt_boundary();
            break;
        default: { // CC CD CE F1
            advance_decoded_eip(cell.length);
            const u8 vector = code == 0xCC ? 3 : code == 0xCE ? 4 : code == 0xF1                                ? 1
                                                 : u8(cell.immediate0);
            do_interrupt(vector, -1, code == 0xCD ? INT_SOFTWARE
                                     : code == 0xF1 ? INT_ICEBP : INT_SOFTWARE_EXCEPTION);
            if (code == 0xCE) charge_instruction_extra(17 - 3);
            break;
        }
    }
}

template<variants V>
template<u16 Code, bool Osize32, bool Memory, u8 Subop>
X86_PRESERVE_NONE void core<V>::cached_far(core *cpu, decoded_cell *cell) {
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->begin_instruction();
#endif

#if defined(X86_SLOW_PROFILE)
    cpu->note_slow_ci(cell);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    cpu->note_ctrans_ci_cell(Code);
#endif
    const u32 entry_eip = cpu->decoded_cell_eip(*cell);
    cpu->regs.EIP = entry_eip;
    far_access<Osize32 ? 1 : 0> access{cpu, cell};
    using T = std::conditional_t<Osize32, u32, u16>;
    if constexpr (Code == 0x9A || Code == 0xEA || Code == 0xFF) {
        u32 target; u16 selector;
        if constexpr (Code == 0xFF) {
            if constexpr (!Memory) { access.fault(6); __builtin_unreachable(); }
            else {
                const auto &ea = cell->ea;
                u32 off = u32(ea.displacement);
                if (ea.base != 0xFF) off += ci_scalar_reg<u32>(cpu->regs, ea.base);
                if (ea.index != 0xFF) off += ci_scalar_reg<u32>(cpu->regs, ea.index) << ea.scale;
                if (!cell->asize32) off &= 0xFFFF;
                const u32 segment = cell->seg_override < 0 ? u32(ea.default_seg) : u32(cell->seg_override);
                target = cpu->template direct_cell_read<T, 0, false, false>(
                    *cell, segment, off, access.prepared);
                // The address size truncates only the EA; the selector follows it.
                const u32 next = cpu->succ(off, sizeof(T));
                selector = cpu->template direct_cell_read<u16, 0, false, false>(
                    *cell, segment, next, access.prepared);
            }
        } else { target = T(cell->immediate0); selector = u16(cell->ea.displacement); }
        constexpr bool call = Code == 0x9A || (Code == 0xFF && Subop == 3);
        const u32 next = cpu->segd[SEG_CS].db ? entry_eip + cell->length :
            (entry_eip & 0xFFFF0000u) | u16(entry_eip + cell->length);
        cpu->far_transfer_body(access, selector, target, call,
                               Code == 0xFF ? next : access.return_pc());
    } else if constexpr (Code == 0xCA || Code == 0xCB) {
        cpu->ret_far_body(access, Code == 0xCA ? u16(cell->immediate0) : 0, Code == 0xCB);
    } else if constexpr (Code == 0xCF) {
        cpu->iret_body(access);
        cpu->request_pending_interrupt_boundary();
    } else if constexpr (Code == 0xCC || Code == 0xCD || Code == 0xCE) {
        if constexpr (Code == 0xCE) {
#if defined(PC_CI_RUNTIME_PROFILES)
            if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->read(FP_OF, flag_consumer::into);
#endif

        }
        if (Code != 0xCE || cpu->regs.F.OF) {
            access.prepare();
            cpu->advance_decoded_eip(cell->length);
            const u8 vector = Code == 0xCC ? 3 : Code == 0xCE ? 4 : u8(cell->immediate0);
            cpu->do_interrupt(vector, -1, Code == 0xCD ? INT_SOFTWARE : INT_SOFTWARE_EXCEPTION);
            if constexpr (Code == 0xCE) cpu->charge_instruction_extra(17 - 3);
        } else cpu->advance_decoded_eip(cell->length);
    } else static_assert(Code == 0, "unhandled direct far-control operation");

    if (access.prepared) [[unlikely]] {
        if (cpu->finish_direct_ci_memory(*cell, true, false)) return;
    } else {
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
typename core<V>::cached_insfunc core<V>::resolve_far_exec(decoded_cell_build &cell) {
    if constexpr (!(traits::timing_p5 || traits::timing_p6)) return nullptr;
    else {
        if (cell.has_lock) return nullptr;
#define CI_FAR(op) case op: return cell.osize32 ? &core::template cached_far<op, true, false, 0> : \
                                                &core::template cached_far<op, false, false, 0>
#define CI_FAR_RM(sub) case sub: \
    if (cell.osize32) return cell.ea.is_reg ? &core::template cached_far<0xFF, true, false, sub> : \
                                            &core::template cached_far<0xFF, true, true, sub>; \
    return cell.ea.is_reg ? &core::template cached_far<0xFF, false, false, sub> : \
                           &core::template cached_far<0xFF, false, true, sub>
        switch (cell.opcode) {
            CI_FAR(0x9A); CI_FAR(0xEA); CI_FAR(0xCA); CI_FAR(0xCB);
            CI_FAR(0xCC); CI_FAR(0xCD); CI_FAR(0xCE); CI_FAR(0xCF);
            case 0xFF: switch (cell.subop) { CI_FAR_RM(3); CI_FAR_RM(5); default: return nullptr; }
            default: return nullptr;
        }
#undef CI_FAR_RM
#undef CI_FAR
    }
}
