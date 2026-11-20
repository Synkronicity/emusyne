template<variants V> template<bool Direct, u8 Guard> template<u32 Extra>
void core<V>::x87_access<Direct, Guard>::prepare() {
    if constexpr (Direct) if (!prepared) {
        cpu->prepare_direct_ci_exception(*cell);
        cpu->d.cyc += Extra;
        prepared = true;
    }
}

template<variants V> template<bool Direct, u8 Guard> template<u32 Extra>
void core<V>::x87_access<Direct, Guard>::fault(u32 vector) {
    prepare<Extra>(); cpu->fault(vector);
}

template<variants V> template<bool Direct, u8 Guard>
void core<V>::x87_access<Direct, Guard>::error() {
    prepare<0>(); cpu->fpu_error();
}

template<variants V> template<bool Direct, u8 Guard>
void core<V>::x87_access<Direct, Guard>::charge() {
    if constexpr (!Direct) cpu->d.cyc += 10;
    else if (prepared) cpu->d.cyc += 10;
}

template<variants V> template<bool Direct, u8 Guard>
u32 core<V>::x87_access<Direct, Guard>::eip() const {
    if constexpr (Direct) return cpu->decoded_cell_eip(*cell);
    else return cpu->d.start_IP;
}

template<variants V> template<bool Direct, u8 Guard>
u32 core<V>::x87_access<Direct, Guard>::offset() const {
    if constexpr (!Direct) return cpu->d.ea_off;
    else {
        const auto &ea = cell->ea;
        u32 off = u32(ea.displacement);
        if (ea.base != 0xFF) off += ci_scalar_reg<u32>(cpu->regs, ea.base);
        if (ea.index != 0xFF) off += ci_scalar_reg<u32>(cpu->regs, ea.index) << ea.scale;
        return cell->asize32 ? off : off & 0xFFFFu;
    }
}

template<variants V> template<bool Direct, u8 Guard>
bool core<V>::x87_access<Direct, Guard>::osize32() const {
    if constexpr (Direct) return cell->osize32;
    else return cpu->d.osize32;
}

template<variants V> template<bool Direct, u8 Guard> template<typename T>
T core<V>::x87_access<Direct, Guard>::read(u32 seg, u32 off) {
    if constexpr (Direct)
        return cpu->template direct_cell_read<T, Guard, false, false, 10>(*cell, seg, off, prepared);
    else {
#if defined(PC_CI_RAW_ONLY) && defined(PC_CI_RAW_WINDOW) && X86_CI_RAW_SITES
        if constexpr (Guard != 0)
            return cpu->template direct_cell_read<T, Guard, false, false, 10>(
                *const_cast<decoded_cell *>(cpu->executing_cell), seg, off, prepared);
#endif
        return cpu->template cached_read<T, Guard == 1, Guard == 2, Guard != 0>(seg, off);
    }
}

template<variants V> template<bool Direct, u8 Guard> template<typename T>
void core<V>::x87_access<Direct, Guard>::write(u32 seg, u32 off, T value) {
    if constexpr (Direct)
        cpu->template direct_cell_write<T, Guard, false, 10>(*cell, seg, off, value, prepared);
    else {
#if defined(PC_CI_RAW_ONLY) && defined(PC_CI_RAW_WINDOW_WRITES) && X86_CI_RAW_SITES
        if constexpr (Guard != 0) {
            cpu->template direct_cell_write<T, Guard, false, 10>(
                *const_cast<decoded_cell *>(cpu->executing_cell), seg, off, value, prepared);
            return;
        }
#endif
        cpu->template cached_write<T, Guard == 1, Guard == 2, Guard != 0>(seg, off, value);
    }
}

template<variants V> template<bool Direct, u8 Guard>
u64 core<V>::x87_access<Direct, Guard>::read64(u32 seg, u32 off) {
    if constexpr (Direct) return read<u64>(seg, off);
#if defined(PC_CI_RAW_ONLY) && defined(PC_CI_RAW_WINDOW) && X86_CI_RAW_SITES
    if constexpr (Guard != 0) return read<u64>(seg, off);
#endif
    cpu->span_chk(seg, off, 8);
    const u32 lo = read<u32>(seg, off);
    const u32 hi = read<u32>(seg, off + 4);
    return static_cast<u64>(lo) | (static_cast<u64>(hi) << 32);
}

template<variants V> template<bool Direct, u8 Guard>
void core<V>::x87_access<Direct, Guard>::write64(u32 seg, u32 off, u64 value) {
    if constexpr (Direct) {
        write<u64>(seg, off, value);
        return;
    }
#if defined(PC_CI_RAW_ONLY) && defined(PC_CI_RAW_WINDOW_WRITES) && X86_CI_RAW_SITES
    if constexpr (Guard != 0) { write<u64>(seg, off, value); return; }
#endif
    cpu->mem_probe(seg, off, 8, true);
    write<u32>(seg, off, static_cast<u32>(value));
    write<u32>(seg, off + 4, static_cast<u32>(value >> 32));
}

template<variants V> template<bool Direct, u8 Guard>
floatx80 core<V>::x87_access<Direct, Guard>::read80(u32 seg, u32 off) {
    if constexpr (Direct)
        cpu->template direct_cell_probe<Guard, 10>(*cell, seg, off, 10, false, prepared);
#if defined(PC_CI_RAW_ONLY) && defined(PC_CI_RAW_WINDOW_WRITES) && X86_CI_RAW_SITES
    else if constexpr (Guard != 0)
        cpu->template direct_cell_probe<Guard, 10>(
            *const_cast<decoded_cell *>(cpu->executing_cell), seg, off, 10, false, prepared);
#endif
    else cpu->mem_probe(seg, off, 10, false);
    floatx80 value;
    value.low = read64(seg, off);
    value.high = read<u16>(seg, off + 8);
    return value;
}

template<variants V> template<bool Direct, u8 Guard>
void core<V>::x87_access<Direct, Guard>::write80(u32 seg, u32 off, X87::core::value value) {
    if constexpr (Direct)
        cpu->template direct_cell_probe<Guard, 10>(*cell, seg, off, 10, true, prepared);
#if defined(PC_CI_RAW_ONLY) && defined(PC_CI_RAW_WINDOW_WRITES) && X86_CI_RAW_SITES
    else if constexpr (Guard != 0)
        cpu->template direct_cell_probe<Guard, 10>(
            *const_cast<decoded_cell *>(cpu->executing_cell), seg, off, 10, true, prepared);
#endif
    else cpu->mem_probe(seg, off, 10, true);
    const floatx80 bits = cpu->fpu.to_x80(value);
    write64(seg, off, bits.low);
    write<u16>(seg, off + 8, bits.high);
}

template<variants V>
typename core<V>::cached_insfunc core<V>::resolve_x87_exec(decoded_cell_build &cell) {
    if constexpr (!traits::isa386) return nullptr;
    if (cell.has_lock) return nullptr;
    switch (cell.opcode) {
        case 0xD8: return resolve_esc_leaf<0xD8>(cell, cell.subop);
        case 0xD9: return resolve_esc_leaf<0xD9>(cell, cell.subop);
        case 0xDA: return resolve_esc_leaf<0xDA>(cell, cell.subop);
        case 0xDB: return resolve_esc_leaf<0xDB>(cell, cell.subop);
        case 0xDC: return resolve_esc_leaf<0xDC>(cell, cell.subop);
        case 0xDD: return resolve_esc_leaf<0xDD>(cell, cell.subop);
        case 0xDE: return resolve_esc_leaf<0xDE>(cell, cell.subop);
        case 0xDF: return resolve_esc_leaf<0xDF>(cell, cell.subop);
        default: return nullptr;
    }
}

template<variants V> template<u8 Opcode, bool Register, u8 Subop, u8 Guard>
X86_PRESERVE_NONE void core<V>::cached_x87(core *cpu, decoded_cell *cell) {
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->begin_instruction();
#endif

#if defined(X86_SLOW_PROFILE)
    cpu->note_slow_ci(cell);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    cpu->note_ctrans_ci_cell(Opcode);
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    const u32 entry = cpu->ci_watch_active ? cpu->decoded_cell_eip(*cell) : 0;
#endif
    x87_access<true, Guard> access{cpu, cell};
    const bool was_narrow = cpu->fpu.native_wide_mask == 0;
    [[clang::always_inline]] esc_387_body<Opcode, Register, Subop>(cpu, access);
    if (was_narrow != (cpu->fpu.native_wide_mask == 0)) cpu->native_mask_refresh();
    if (access.prepared) [[unlikely]] {
        if (cpu->finish_direct_ci_memory(*cell, access.prepared)) return;
    } else {
#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_MEMORY_TIMING)
        cpu->note_ci_profile_retire(Opcode, cell->opcode2);
#endif

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (cpu->ci_watch_active) [[unlikely]]
            cpu->ci_value_watch(cell, entry);
#endif
    }
    decoded_cell *next = cell + 1;
    [[clang::musttail]] return X86_CI_CELL_TARGET(cpu, next)(cpu, next);
}
