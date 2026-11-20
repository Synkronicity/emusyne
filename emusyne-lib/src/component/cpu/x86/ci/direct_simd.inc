template<variants V> template<bool Direct, u8 Guard>
void core<V>::simd_access<Direct, Guard>::prepare() {
    if constexpr (Direct) if (!prepared) {
        cpu->prepare_direct_ci_exception(*cell);
        prepared = true;
    }
}

template<variants V> template<bool Direct, u8 Guard>
void core<V>::simd_access<Direct, Guard>::fault(u32 vector) {
    prepare(); cpu->fault(vector);
}

template<variants V> template<bool Direct, u8 Guard>
void core<V>::simd_access<Direct, Guard>::x87_wait() {
    if (host_fp_errors && cpu->fpu.pending()) [[unlikely]] { prepare(); cpu->fpu_error(); }
}

template<variants V> template<bool Direct, u8 Guard>
void core<V>::simd_access<Direct, Guard>::charge(u32 amount) {
    if constexpr (!Direct) cpu->d.cyc += amount;
    else if (prepared) cpu->d.cyc += amount;
}

template<variants V> template<bool Direct, u8 Guard> template<typename core<V>::rm_form Form>
void core<V>::simd_access<Direct, Guard>::prepare_modrm() {
    if constexpr (!Direct) cpu->template prepare_modrm<Form>();
}
#define X86_SIMD_OPERAND(type, name, cell_value, decoded_value) \
template<variants V> template<bool Direct, u8 Guard> \
type core<V>::simd_access<Direct, Guard>::name() const { \
    if constexpr(Direct) return cell->cell_value; \
    else return cpu->d.decoded_value; \
}
X86_SIMD_OPERAND(u8, opcode2, opcode2, opcode2)
X86_SIMD_OPERAND(u8, modrm, modrm, modrm)
X86_SIMD_OPERAND(u8, rep, rep, rep)
X86_SIMD_OPERAND(bool, osize32, osize32, osize32)
X86_SIMD_OPERAND(bool, asize32, asize32, asize32)
X86_SIMD_OPERAND(bool, is_reg, ea.is_reg, ea_is_reg)
X86_SIMD_OPERAND(i32, segment_override, seg_override, seg_override)
#undef X86_SIMD_OPERAND
template<variants V> template<bool Direct, u8 Guard>
u32 core<V>::simd_access<Direct, Guard>::segment() const {
    if constexpr (Direct) return cell->seg_override < 0 ? u32(cell->ea.default_seg) : u32(cell->seg_override);
    else return cpu->d.ea_seg;
}

template<variants V> template<bool Direct, u8 Guard>
u32 core<V>::simd_access<Direct, Guard>::offset() const {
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
u32 core<V>::simd_access<Direct, Guard>::succ(u32 off, u32 n) const {
    return off + n; // address size applies to the initial EA, not operand pieces
}

template<variants V> template<bool Direct, u8 Guard>
u8 core<V>::simd_access<Direct, Guard>::immediate8() {
    if constexpr (Direct) return u8(cell->immediate0);
    else return cpu->immediate8();
}

template<variants V> template<bool Direct, u8 Guard> template<typename T>
void core<V>::simd_access<Direct, Guard>::set_gpr(u32 reg, T value) {
    ci_scalar_reg<T>(cpu->regs, reg, value);
}

template<variants V> template<bool Direct, u8 Guard> template<typename T>
T core<V>::simd_access<Direct, Guard>::read(u32 seg, u32 off) {
    if constexpr (Direct) return cpu->template direct_cell_read<T, Guard, false, false>(*cell, seg, off, prepared);
    else return cpu->template cached_read<T, Guard != 0, false, Guard != 0>(seg, off);
}

template<variants V> template<bool Direct, u8 Guard> template<typename T>
void core<V>::simd_access<Direct, Guard>::write(u32 seg, u32 off, T value) {
    if constexpr (Direct) cpu->template direct_cell_write<T, Guard, false>(*cell, seg, off, value, prepared);
    else cpu->template cached_write<T, Guard != 0, false, Guard != 0>(seg, off, value);
}

template<variants V> template<bool Direct, u8 Guard>
u64 core<V>::simd_access<Direct, Guard>::read64(u32 seg, u32 off) {
    if constexpr (!Direct) return cpu->template fpu_rd64_impl<Guard>(seg, off);
    else return read<u64>(seg, off);
}

template<variants V> template<bool Direct, u8 Guard>
void core<V>::simd_access<Direct, Guard>::write64(u32 seg, u32 off, u64 value) {
    if constexpr (!Direct) cpu->template fpu_wr64_impl<Guard>(seg, off, value);
    else write<u64>(seg, off, value);
}

template<variants V> template<bool Direct, u8 Guard>
template<typename T, typename core<V>::rm_form Form>
T core<V>::simd_access<Direct, Guard>::read_rm() {
    if constexpr (!Direct) return cpu->template read_rm_form<T, Form, false, Guard>();
    else if constexpr (Form == rm_form::memory) return read<T>(segment(), offset());
    else return ci_scalar_reg<T>(cpu->regs, modrm() & 7);
}

template<variants V> template<bool Direct, u8 Guard>
template<typename T, typename core<V>::rm_form Form>
void core<V>::simd_access<Direct, Guard>::write_rm(T value) {
    if constexpr (!Direct) cpu->template write_rm_form<T, Form, Guard>(value);
    else if constexpr (Form == rm_form::memory) write<T>(segment(), offset(), value);
    else set_gpr<T>(modrm() & 7, value);
}

template<variants V> template<bool Direct, u8 Guard>
void core<V>::simd_access<Direct, Guard>::probe(u32 seg, u32 off, u32 size, bool write,
                                              bool ordered) {
    if constexpr (Direct) {
        if (!ordered && size <= 8 &&
            (Guard == 1 || (Guard == 2 && off > cpu->segd[seg].limit) ||
             (Guard == 0 && cpu->direct_ci_raw_eligible(*cell, seg, write)))) return;
        cpu->template direct_cell_probe<Guard>(*cell, seg, off, size, write, prepared);
        return;
    }
#if defined(PC_CI_RAW_ONLY) && defined(PC_CI_RAW_WINDOW_WRITES) && X86_CI_RAW_SITES
    if constexpr (Guard != 0) {
        if (!ordered && size <= 8) return;
        cpu->template direct_cell_probe<1>(*const_cast<decoded_cell *>(cpu->executing_cell),
                                           seg, off, size, write, prepared);
        return;
    }
#endif
    cpu->mem_probe(seg, off, size, write);
}

template<variants V> template<u8 Opcode2, bool Memory, u8 Guard>
X86_PRESERVE_NONE void core<V>::cached_simd(core *cpu, decoded_cell *cell) {
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->begin_instruction();
#endif

#if defined(X86_SLOW_PROFILE)
    cpu->note_slow_ci(cell);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    cpu->note_ctrans_ci_cell(0x0F);
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    const u32 entry = cpu->ci_watch_active ? cpu->decoded_cell_eip(*cell) : 0;
#endif
    simd_access<true, Guard> access{cpu, cell};
    constexpr rm_form form = Memory ? rm_form::memory : rm_form::reg;
    bool handled;
    if constexpr (original_mmx_0f(Opcode2)) {
        [[clang::always_inline]] handled = mmx_body<Opcode2, form>(cpu, access);
    } else {
        [[clang::always_inline]] handled = sse_body<Opcode2, form>(cpu, access);
    }
    if (!handled) access.fault(6);
    if (access.prepared) [[unlikely]] {
        if (cpu->finish_direct_ci_memory(*cell, access.prepared)) return;
    } else {
#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_MEMORY_TIMING)
        cpu->note_ci_profile_retire(0x0F, Opcode2);
#endif

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (cpu->ci_watch_active) [[unlikely]]
            cpu->ci_value_watch(cell, entry);
#endif
    }
    decoded_cell *next = cell + 1;
    [[clang::musttail]] return X86_CI_CELL_TARGET(cpu, next)(cpu, next);
}

template<variants V>
typename core<V>::cached_insfunc core<V>::resolve_simd_exec(decoded_cell_build &cell) {
    if (cell.opcode != 0x0F || cell.has_lock) return nullptr;
    const auto bind = [&]<u8 Op>() -> cached_insfunc {
        if constexpr ((traits::isa_mmx && original_mmx_0f(Op)) ||
                     (traits::isa_fxsr && Op == 0xAE) ||
                     (traits::isa_sse && katmai_simd_0f(Op))) {
            if (cell.ea.is_reg || Op == 0x77) return &cached_simd<Op, false, false>;
            const bool write = Op == 0x7E || Op == 0x7F || Op == 0xE7 ||
                Op == 0x11 || Op == 0x13 || Op == 0x17 || Op == 0x29 || Op == 0x2B ||
                (Op == 0xAE && (cell.subop == 0 || cell.subop == 3));
            if (add_ci_memory_guard(cell, write)) return &cached_simd<Op, true, 1>;
            if (add_ci_ed_memory_guard(cell, write)) return &cached_simd<Op, true, 2>;
            return &cached_simd<Op, true, false>;
        }
        return nullptr;
    };
    switch (cell.opcode2) {
#define X86_SIMD_CASE(op) case op: return bind.template operator()<op>();
        X86_SIMD_CASE(0x10) X86_SIMD_CASE(0x11) X86_SIMD_CASE(0x12) X86_SIMD_CASE(0x13)
        X86_SIMD_CASE(0x14) X86_SIMD_CASE(0x15) X86_SIMD_CASE(0x16) X86_SIMD_CASE(0x17)
        X86_SIMD_CASE(0x18) X86_SIMD_CASE(0x28) X86_SIMD_CASE(0x29) X86_SIMD_CASE(0x2A)
        X86_SIMD_CASE(0x2B) X86_SIMD_CASE(0x2C) X86_SIMD_CASE(0x2D) X86_SIMD_CASE(0x2E)
        X86_SIMD_CASE(0x2F) X86_SIMD_CASE(0x50) X86_SIMD_CASE(0x51) X86_SIMD_CASE(0x52)
        X86_SIMD_CASE(0x53) X86_SIMD_CASE(0x54) X86_SIMD_CASE(0x55) X86_SIMD_CASE(0x56)
        X86_SIMD_CASE(0x57) X86_SIMD_CASE(0x58) X86_SIMD_CASE(0x59) X86_SIMD_CASE(0x5C)
        X86_SIMD_CASE(0x5D) X86_SIMD_CASE(0x5E) X86_SIMD_CASE(0x5F) X86_SIMD_CASE(0x60)
        X86_SIMD_CASE(0x61) X86_SIMD_CASE(0x62) X86_SIMD_CASE(0x63) X86_SIMD_CASE(0x64)
        X86_SIMD_CASE(0x65) X86_SIMD_CASE(0x66) X86_SIMD_CASE(0x67) X86_SIMD_CASE(0x68)
        X86_SIMD_CASE(0x69) X86_SIMD_CASE(0x6A) X86_SIMD_CASE(0x6B) X86_SIMD_CASE(0x6E)
        X86_SIMD_CASE(0x6F) X86_SIMD_CASE(0x70) X86_SIMD_CASE(0x71) X86_SIMD_CASE(0x72)
        X86_SIMD_CASE(0x73) X86_SIMD_CASE(0x74) X86_SIMD_CASE(0x75) X86_SIMD_CASE(0x76)
        X86_SIMD_CASE(0x77) X86_SIMD_CASE(0x7E) X86_SIMD_CASE(0x7F) X86_SIMD_CASE(0xAE)
        X86_SIMD_CASE(0xC2) X86_SIMD_CASE(0xC4) X86_SIMD_CASE(0xC5) X86_SIMD_CASE(0xC6)
        X86_SIMD_CASE(0xD1) X86_SIMD_CASE(0xD2) X86_SIMD_CASE(0xD3) X86_SIMD_CASE(0xD5)
        X86_SIMD_CASE(0xD7) X86_SIMD_CASE(0xD8) X86_SIMD_CASE(0xD9) X86_SIMD_CASE(0xDA)
        X86_SIMD_CASE(0xDB) X86_SIMD_CASE(0xDC) X86_SIMD_CASE(0xDD) X86_SIMD_CASE(0xDE)
        X86_SIMD_CASE(0xDF) X86_SIMD_CASE(0xE0) X86_SIMD_CASE(0xE1) X86_SIMD_CASE(0xE2)
        X86_SIMD_CASE(0xE3) X86_SIMD_CASE(0xE4) X86_SIMD_CASE(0xE5) X86_SIMD_CASE(0xE7)
        X86_SIMD_CASE(0xE8) X86_SIMD_CASE(0xE9) X86_SIMD_CASE(0xEA) X86_SIMD_CASE(0xEB)
        X86_SIMD_CASE(0xEC) X86_SIMD_CASE(0xED) X86_SIMD_CASE(0xEE) X86_SIMD_CASE(0xEF)
        X86_SIMD_CASE(0xF1) X86_SIMD_CASE(0xF2) X86_SIMD_CASE(0xF3) X86_SIMD_CASE(0xF5)
        X86_SIMD_CASE(0xF6) X86_SIMD_CASE(0xF7) X86_SIMD_CASE(0xF8) X86_SIMD_CASE(0xF9)
        X86_SIMD_CASE(0xFA) X86_SIMD_CASE(0xFC) X86_SIMD_CASE(0xFD) X86_SIMD_CASE(0xFE)
#undef X86_SIMD_CASE
        default : return nullptr;
    }
}
