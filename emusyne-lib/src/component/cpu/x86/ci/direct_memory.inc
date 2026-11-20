template<u16 Code, u8 Subop>
inline constexpr bool ci_memory_writes =
    (Code < 0x40 && (Code & 7) < 2 && (Code >> 3) != ALU_cmp) ||
    (Code >= 0x80 && Code <= 0x83 && Subop != ALU_cmp) ||
    (Code >= 0x86 && Code <= 0x89) || Code == 0xA2 || Code == 0xA3 ||
    Code == 0xC6 || Code == 0xC7 || Code == 0xC0 || Code == 0xC1 ||
    (Code >= 0xD0 && Code <= 0xD3) || Code == 0xFE || Code == 0xFF ||
    ((Code == 0xF6 || Code == 0xF7) && (Subop == 2 || Subop == 3)) ||
    (Code >= 0x190 && Code <= 0x19F) ||
    Code == 0x1AB || Code == 0x1B3 || Code == 0x1BB ||
    (Code == 0x1BA && Subop != 4) ||
    Code == 0x1A4 || Code == 0x1A5 || Code == 0x1AC || Code == 0x1AD ||
    Code == 0x1B0 || Code == 0x1B1 || Code == 0x1C0 || Code == 0x1C1;

template<u16 Code>
inline constexpr bool ci_memory_changes_flags =
    !(Code >= 0x88 && Code <= 0x8B) && !(Code >= 0xA0 && Code <= 0xA3) &&
    Code != 0x86 && Code != 0x87 && Code != 0xC6 && Code != 0xC7 &&
    !(Code >= 0x140 && Code <= 0x14F) && !(Code >= 0x190 && Code <= 0x19F) &&
    Code != 0x1B6 && Code != 0x1B7 && Code != 0x1BE && Code != 0x1BF;

template<variants V>
bool core<V>::direct_ci_raw_eligible(const decoded_cell &cell, u32 seg, bool write) const {
#if defined(PC_CI_RAW_ONLY)
    if constexpr (ci_fault::raw_sites_available) {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (native_lockstep && bus_ptr == this) return false;
#endif
        return cached_chain_host_mmu && !cached_chain_force_checked &&
            !(cell.prefix_cycles & decoded_cell_checked_memory) &&
            (!write || !(cell.prefix_cycles & decoded_cell_checked_write)) &&
            (write ? segd[seg].flat_write : segd[seg].flat) &&
            !(traits::isa486 && (regs.CR0 & 0x00040000u) && regs.F.AC && cpl() == 3);
    }
#endif
    return false;
}

template<variants V>
u32 core<V>::decoded_cell_eip(const decoded_cell &cell) const {
    const u32 next = cached_block_start_eip + cell.pc_offset;
    if (traits::isa386 && segd[SEG_CS].db) return next;
    return (cached_block_start_eip & 0xFFFF0000u) | static_cast<u16>(next);
}

template<variants V>
void core<V>::prepare_direct_ci_exception(decoded_cell &cell) {
    regs.EIP = decoded_cell_eip(cell);
    clear_access_cpl();
    clear_cached_instruction_transients();
    d.start_IP = regs.EIP;
    start_regs.CS = regs.CS;
    start_regs.EIP = regs.EIP;
    restart_eip_only = true;
    executing_cell = &cell;
    immediate_index = 0;
    d.seg_override = cell.seg_override;
    d.osize32 = cell.osize32;
    d.asize32 = cell.asize32;
    d.rep = cell.rep;
    d.has_lock = cell.has_lock;
    d.opcode = cell.opcode;
    d.opcode2 = cell.opcode2;
    d.modrm = cell.modrm;
    d.fetched = cell.length;
    d.cyc = decoded_prefix_cycles(cell);
}

template<variants V>
bool core<V>::finish_direct_ci_memory(decoded_cell &cell, bool prepared, bool advance,
                                      bool already_profiled) {
    if (!prepared) prepare_direct_ci_exception(cell);
    if (advance) advance_decoded_eip(cell.length);
    u32 consumed;
    if (cached_post_instruction_fault_possible()) {
        consumed = finish_cached_instruction(false, &cell, already_profiled);
    } else {
        consumed = cell.modeled_cycles;
#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_MEMORY_TIMING)
        if (!already_profiled) note_ci_profile_retire(cell.opcode, cell.opcode2);
#endif

    }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (!already_profiled && ci_watch_active) [[unlikely]]
        ci_value_watch(&cell, d.start_IP, consumed);
#endif
    if (native_code_write_ci_resume_exit_after_retry) {
        native_code_write_ci_resume_exit_after_retry = false;
        virtual_end() = true;
    }
    if (virtual_end()) {
        *cached_chain_master_cycles += settle_virtual_block_escape(consumed, true);
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        const u32 slot = static_cast<u32>(&cell - active_cached_block->cells.data());
        const auto *region = active_cached_block->region_data();
        const u32 owner_retired = region ? region->sites[slot].local_retired + 1 : slot + 1;
        assert(owner_retired >= cached_chain_settled_cells);
        cached_chain_retired += owner_retired - cached_chain_settled_cells;
        cached_chain_settled_cells = 0;
#endif
        cached_chain_settled_cycles = 0;
        executing_cell = nullptr;
        return true;
    }
    executing_cell = nullptr;
    return false;
}

template<variants V>
bool core<V>::can_install_ci_source_store_successor(const decoded_cell *writer) const {
    auto *owner = active_cached_block;
    if (!cached_chain_active || !owner || !writer || owner->cells.empty()) return false;
    auto *base = owner->cells.data();
    const uintptr_t address = reinterpret_cast<uintptr_t>(writer);
    const uintptr_t first = reinterpret_cast<uintptr_t>(base);
    if (address < first || address - first >= owner->cells.size() * sizeof(*base) ||
        (address - first) % sizeof(*base)) return false;
    const u32 index = static_cast<u32>((address - first) / sizeof(*base));
    if (!owner->instruction_slot(index) || index + 1 >= owner->cells.size()) return false;
    const auto *successor = base + index + 1;
    if (ci_source_store_exit.owner) {
        return ci_source_store_exit.owner == owner &&
               ci_source_store_exit.writer == writer &&
               ci_source_store_exit.successor == successor;
    }
    return true;
}

template<variants V>
bool core<V>::install_ci_source_store_successor(decoded_cell *writer) {
    if (!can_install_ci_source_store_successor(writer)) return false;
    if (ci_source_store_exit.owner) return true;
    auto *owner = active_cached_block;
    auto *successor = writer + 1;
    ci_source_store_exit = {owner, writer, successor, successor->exec};
    successor->exec = &core::cached_ci_source_store_successor;
    return true;
}

template<variants V>
void core<V>::restore_ci_source_store_successor() {
    auto &pending = ci_source_store_exit;
    if (!pending.owner) return;
    auto *successor = pending.successor;
    const auto original = pending.original;
    assert(successor == pending.writer + 1 &&
           successor->exec == &core::cached_ci_source_store_successor);
    pending = {};
    successor->exec = original;
}

template<variants V>
X86_PRESERVE_NONE void core<V>::cached_ci_source_store_successor(
    core *cpu, decoded_cell *successor) {
    const auto pending = cpu->ci_source_store_exit;
    if (!pending.owner || pending.owner != cpu->active_cached_block ||
        pending.successor != successor) std::abort();
    cpu->restore_ci_source_store_successor();
    auto &writer = *pending.writer;
    if (writer.deferred_eip) {
        const u32 start = cpu->decoded_cell_eip(writer);
        cpu->regs.EIP = traits::isa386 && cpu->segd[SEG_CS].db
            ? start + writer.length : (start & 0xFFFF0000u) | u16(start + writer.length);
    }
    cpu->virtual_end() = true;
    (void)cpu->finish_direct_ci_memory(writer, true, false, true);
}

template<variants V>
template<u16 Code, bool Osize32, u8 Subop, u8 Guard, bool BaseOnly>
X86_PRESERVE_NONE void core<V>::cached_memory(core *cpu, decoded_cell *cell) {
    constexpr u8 memory_guard = Guard & 3;
    constexpr bool raw = memory_guard != 0, fixed_a32 = (Guard & 4) != 0;
    static_assert(!(Guard & 8) || Guard == 8);
    static_assert(!BaseOnly || ((Code == 0x89 || Code == 0x8B) && Osize32 &&
                                (Guard == 5 || Guard == 6)));
    using T = ci_scalar_type<Code, Osize32>;
    using M = std::conditional_t<Code == 0x1B6 || Code == 0x1BE, u8,
              std::conditional_t<Code == 0x1B7 || Code == 0x1BF, u16, T>>;
    constexpr bool write = ci_memory_writes<Code, Subop>;
    constexpr bool shift = Code == 0xC0 || Code == 0xC1 || (Code >= 0xD0 && Code <= 0xD3);
    constexpr bool double_shift = Code == 0x1A4 || Code == 0x1A5 || Code == 0x1AC || Code == 0x1AD;
    const bool zero_count = [&] {
        if constexpr (shift) {
#if defined(EMUSYNE_X64_PARA)
            // Native P6 Group 2 requires paging write permission even when the masked
            // count is zero.
            if constexpr (traits::isa686) return false;
#endif
            return ((Code == 0xC0 || Code == 0xC1 ? cell->immediate0 :
                     Code < 0xD2 ? 1 : cpu->regs.CL) & 31) == 0;
        }
        else if constexpr (double_shift) {
#if defined(EMUSYNE_X64_PARA)
            if constexpr (traits::isa686) return false; // hardware write permission, also at count zero
#endif
            return (((Code & 1) ? cpu->regs.CL : cell->immediate0) & 31) == 0;
        }
        else return false;
    }();
    const auto &ea = cell->ea;
    const u32 seg = [&] {
        if constexpr (BaseOnly) return (cell->immediate0 >> 8) & 7u;
        else return cell->seg_override < 0 ? static_cast<u32>(ea.default_seg) :
                                             static_cast<u32>(cell->seg_override);
    }();
    u32 off;
    if constexpr (BaseOnly) {
        u32 base;
        __builtin_memcpy(&base, reinterpret_cast<const u8 *>(&cpu->regs) +
                                    static_cast<u8>(cell->immediate0), sizeof(base));
        off = static_cast<u32>(ea.displacement) + base;
    } else if constexpr (Code >= 0xA0 && Code <= 0xA3) off = cell->immediate0;
    else {
        off = static_cast<u32>(ea.displacement);
        if (ea.base != 0xFF) off += ci_scalar_reg<u32>(cpu->regs, ea.base);
        if (ea.index != 0xFF) off += ci_scalar_reg<u32>(cpu->regs, ea.index) << ea.scale;
    }
    if constexpr (!fixed_a32) if (!cell->asize32) off &= 0xFFFF;
    if constexpr (Code == 0x1A3 || Code == 0x1AB || Code == 0x1B3 || Code == 0x1BB) {
        const i32 bit = Osize32 ? static_cast<i32>(ci_scalar_reg<u32>(cpu->regs, (cell->modrm >> 3) & 7)) :
                                 static_cast<i16>(ci_scalar_reg<u16>(cpu->regs, (cell->modrm >> 3) & 7));
        off += (bit >> (Osize32 ? 5 : 4)) * sizeof(T);
        if (!cell->asize32) off &= 0xFFFF;
    }
    if constexpr (!raw) {
        if constexpr (Guard == 0) {
            if (cpu->direct_ci_raw_eligible(*cell, seg, write)) [[likely]] {
                [[clang::musttail]] return cached_memory<Code, Osize32, Subop, 1>(cpu, cell);
            }
        }
        cpu->prepare_direct_ci_exception(*cell);
    }
    if constexpr (!raw && (shift || double_shift)) {
        // Zero-count rule: segment writeability is still checked, but ordinary shifts read only
        // and SHLD/SHRD access no page.
        if (zero_count && (cpu->regs.CR0 & 1) && !cpu->regs.F.VM && !cpu->segd[seg].wr)
            cpu->fault_err(13, 0);
    }

    if constexpr (!(Guard & 8)) {
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->begin_instruction();
#endif

#if defined(X86_SLOW_PROFILE)
    cpu->note_slow_ci(cell);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    cpu->note_ctrans_ci_cell(Code >= 0x100 ? 0x0F : Code);
#endif
    if constexpr (Code >= 0x88 && Code <= 0x8B) {
        constexpr u8 Opcode = Code, form = Code & 3, MemoryGuard = memory_guard;
        constexpr bool GuardedFlatPaged = memory_guard == 1, GuardedEdPaged = memory_guard == 2;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->ci_profile) [[unlikely]] {
            constexpr bool write = form < 2;
            constexpr u32 size = form == 0 || form == 2 ? 1u : Osize32 ? 4u : 2u;
            constexpr u32 op_index = Opcode - 0x88;
            u32 shape = 0;
            bool flat = GuardedFlatPaged || GuardedEdPaged;
            if constexpr (MemoryGuard == 0 || MemoryGuard == 3) {
                const bool common = cpu->software_mmu_enabled &&
                    (cpu->regs.CR0 & 0x80000000u) && cpu->cpl() == 3 &&
                    !(traits::isa486 && (cpu->regs.CR0 & 0x00040000u) && cpu->regs.F.AC);
                flat = write ? cpu->segd[seg].flat_write : cpu->segd[seg].flat;
                const bool ed = cpu->segd[seg].ed && cpu->segd[seg].base == 0 && cpu->segd[seg].db &&
                    (!write || cpu->segd[seg].wr);
                shape = common && flat ? 1u : common && ed ? 2u : 3u;
            }
            cpu->ci_profile->mov_form[Opcode - 0x88][Osize32][0][MemoryGuard]++;
            if constexpr (fixed_a32)
                cpu->ci_profile->mov_fixed_a32[MemoryGuard]++;
            cpu->ci_profile->mov_memory_shape[write][shape]++;

            const u32 ea_shape = (ea.base != 0xFF ? 1u : 0u) |
                                 (ea.index != 0xFF ? 2u : 0u) |
                                 (ea.displacement != 0 ? 4u : 0u);
            cpu->ci_profile->mov_ea_shape[op_index][ea.address32][ea_shape]++;
            const u32 ea_form = (ea.base != 0xFF ? 1u : 0u) |
                                (ea.index != 0xFF ? 2u : 0u);
            const u32 segment_provenance = cell->seg_override < 0
                ? (ea.default_seg == SEG_SS ? 1u : 0u)
                : 2u + (static_cast<u32>(cell->seg_override) & 7u);
            cpu->ci_profile->mov_ea_joint[op_index][Osize32][MemoryGuard][ea.address32]
                                         [ea_form][ea.displacement != 0]
                                         [segment_provenance]++;
            cpu->ci_profile->mov_ea_register[op_index][0][ea.base == 0xFF ? 8u : ea.base]++;
            cpu->ci_profile->mov_ea_register[op_index][1][ea.index == 0xFF ? 8u : ea.index]++;
            const i32 displacement = ea.displacement;
            const u32 displacement_class = displacement == 0 ? 0u :
                displacement >= -128 && displacement <= 127 ? 1u : 2u;
            cpu->ci_profile->mov_ea_displacement[op_index][displacement_class]++;
            if (ea.index != 0xFF) cpu->ci_profile->mov_ea_scale[op_index][ea.scale]++;
            cpu->ci_profile->mov_ea_segment[op_index][seg & 7u]++;
            const u32 linear = flat ? off : cpu->phys(seg, off);
            cpu->ci_profile->mov_ea_page_shape[op_index][((linear & 0xFFF) + size > 0x1000 || (!cell->asize32 && off + size > 0x10000))]++;
        }
#endif

    }
    }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    const u32 instruction_eip = cpu->ci_watch_active ? cpu->decoded_cell_eip(*cell) : 0;
#endif
    if constexpr (raw) {
        if (memory_guard == 2 && off <= cpu->segd[seg].limit) [[unlikely]] {
            [[clang::musttail]] return cached_memory<Code, Osize32, Subop, 8>(cpu, cell);
        }
        if constexpr (memory_guard == 3) {
            const auto &descriptor = cpu->segd[seg];
            if (cpu->decoded_cell_eip(*cell) + cell->length > cpu->segd[SEG_CS].limit ||
                !descriptor.valid || descriptor.ed ||
                static_cast<u64>(off) + sizeof(M) - 1 > descriptor.limit ||
                (write && !descriptor.wr && (cpu->regs.CR0 & 1) && !cpu->regs.F.VM)) [[unlikely]] {
                [[clang::musttail]] return cached_memory<Code, Osize32, Subop, 8>(cpu, cell);
            }
        }
    }
    const u32 linear = memory_guard == 3 ? cpu->phys(seg, off) : off;
    const u8 *host = nullptr;
    if constexpr (raw) host = write && !zero_count ? cpu->host_mmu_raw_write_at(linear) :
                                     cpu->host_mmu_raw_read_at(linear);
    // RMW resolves with write intent before its first read. MOV/SET are write-only, so no
    // destination load, including a spurious MMIO read, occurs.
    rmw_access<M> access;
    auto read_rm = [&]() __attribute__((always_inline)) -> M {
        if constexpr (raw) {
#if X86_CI_RAW_SITES
            return ci_fault::load_rmw<M>(cpu, cell, host, write && !zero_count);
#else
            __builtin_unreachable();
#endif
        } else if constexpr (write) {
            if constexpr (shift) {
                if (zero_count)
                    return cpu->template cached_read<M, false, false, false, false, false, true>(seg, off);
            }
            access = cpu->template resolve_rmw<M, false, false, true>(seg, off);
            return access.value;
        } else return cpu->template cached_read<M, false, false, false, false, false, true>(seg, off);
    };
    auto write_rm = [&](M value, bool zero_shift = false) __attribute__((always_inline)) {
        if constexpr (!raw) {
            if (zero_shift) return;
        }
        if constexpr (raw) {
#if X86_CI_RAW_SITES
            ci_fault::store<M>(cpu, cell, const_cast<u8 *>(host), value);
#else
            __builtin_unreachable();
#endif
        } else if constexpr ((Code >= 0x88 && Code <= 0x89) ||
                             Code == 0xA2 || Code == 0xA3 ||
                             Code == 0xC6 || Code == 0xC7 ||
                             (Code >= 0x190 && Code <= 0x19F)) {
            cpu->template cached_write<M, false, false, false, false, false, true>(seg, off, value);
        } else cpu->commit_rmw(access, value);
    };
    FLAGS_t flags = cpu->regs.F;
    [[clang::always_inline]] execute_cached_operation<Code, Osize32, Subop, true>(
        cpu, *cell, flags, read_rm, write_rm);
    if constexpr (ci_memory_changes_flags<Code> && !((Code == 0xF6 || Code == 0xF7) && Subop == 2)) {
        // Memory arithmetic can change only the arithmetic flags.
#if X86_FLAGS_NZCV
        cpu->regs.F.NZCV = flags.NZCV;
        cpu->regs.F.PA = flags.PA;
#else
        cpu->regs.F.CF = flags.CF;
        cpu->regs.F.PF = flags.PF;
        cpu->regs.F.AF = flags.AF;
        cpu->regs.F.ZF = flags.ZF;
        cpu->regs.F.SF = flags.SF;
        cpu->regs.F.OF = flags.OF;
#endif
    }
    if constexpr (!raw) {
        if (cpu->finish_direct_ci_memory(*cell, true)) return;
    } else {
#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_MEMORY_TIMING)
        cpu->note_ci_profile_retire(cell->opcode, cell->opcode2);
#endif

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (cpu->ci_watch_active) [[unlikely]]
            cpu->ci_value_watch(cell, instruction_eip);
#endif
    }
    decoded_cell *next = cell + 1;
    [[clang::musttail]] return X86_CI_CELL_TARGET(cpu, next)(cpu, next);
}

template<variants V>
template<u16 Code, bool Osize32, u8 Subop>
typename core<V>::cached_insfunc core<V>::select_direct_memory(decoded_cell_build &cell) {
    const auto bind = [&]<u8 Guard>() -> cached_insfunc {
        if constexpr (Code >= 0x88 && Code <= 0x8B) {
            if (cached_mov_leaf_observer)
                cached_mov_leaf_observer->cells[Code - 0x88][Osize32][cell.asize32]
                    [Guard & 3][Guard >> 2]++;
        }
        if constexpr ((Code == 0x89 || Code == 0x8B) && Osize32 &&
                     (Guard == 5 || Guard == 6)) {
            if (cell.ea.address32 && cell.ea.base < 8 && cell.ea.index == 0xFF) {
                if (cached_mov_leaf_observer)
                    cached_mov_leaf_observer->base_only[Code == 0x8B][Guard == 6]++;
                return &core::template cached_memory<Code, Osize32, Subop, Guard, true>;
            }
        }
        return &core::template cached_memory<Code, Osize32, Subop, Guard>;
    };
#if defined(PC_CI_RAW_ONLY)
    if constexpr (ci_fault::raw_sites_available) {
        if (segd[SEG_CS].limit != UINT32_MAX) {
            if (add_ci_host_mmu_guard(cell)) return bind.template operator()<3>();
            return bind.template operator()<0>();
        }
        constexpr bool fixed_eligible = Code >= 0x88 && Code <= 0x8B &&
                                        (!(Code & 1) || Osize32);
        if (add_ci_memory_guard(cell, ci_memory_writes<Code, Subop>)) {
            if constexpr (fixed_eligible) if (cell.asize32)
                return bind.template operator()<5>();
            return bind.template operator()<1>();
        }
        if (add_ci_ed_memory_guard(cell, ci_memory_writes<Code, Subop>)) {
            if constexpr (fixed_eligible) if (cell.asize32)
                return bind.template operator()<6>();
            return bind.template operator()<2>();
        }
        if (add_ci_host_mmu_guard(cell)) return bind.template operator()<3>();
    }
#endif
    return bind.template operator()<0>();
}

template<variants V>
template<u16 Code, bool Osize32>
typename core<V>::cached_insfunc core<V>::resolve_direct_memory_group(decoded_cell_build &cell) {
#define CI_MEMORY_SUB(n) case n: return select_direct_memory<Code, Osize32, n>(cell)
    if constexpr (Code == 0xFE || Code == 0xFF) {
        switch (cell.subop) { CI_MEMORY_SUB(0); CI_MEMORY_SUB(1); default: return nullptr; }
    } else if constexpr (Code == 0xF6 || Code == 0xF7) {
        switch (cell.subop) {
            CI_MEMORY_SUB(0); CI_MEMORY_SUB(1); CI_MEMORY_SUB(2);
            CI_MEMORY_SUB(3); CI_MEMORY_SUB(4); CI_MEMORY_SUB(5);
            default: return nullptr;
        }
    } else if constexpr (Code == 0x1BA) {
        switch (cell.subop) {
            CI_MEMORY_SUB(4); CI_MEMORY_SUB(5); CI_MEMORY_SUB(6); CI_MEMORY_SUB(7);
            default: return nullptr;
        }
    } else {
        switch (cell.subop) {
            CI_MEMORY_SUB(0); CI_MEMORY_SUB(1); CI_MEMORY_SUB(2); CI_MEMORY_SUB(3);
            CI_MEMORY_SUB(4); CI_MEMORY_SUB(5); CI_MEMORY_SUB(6); CI_MEMORY_SUB(7);
            default: return nullptr;
        }
    }
#undef CI_MEMORY_SUB
}

template<variants V>
typename core<V>::cached_insfunc core<V>::resolve_memory_exec(decoded_cell_build &cell) {
    if constexpr (!(traits::timing_p5 || traits::timing_p6)) return nullptr;
    else {
        if (cell.has_lock || (cell.ea.is_reg && !(cell.opcode >= 0xA0 && cell.opcode <= 0xA3)))
            return nullptr;
#define CI_MEMORY(op) case op: return (cell.osize32 && !ci_scalar_byte<op>) ? select_direct_memory<op, true, 0>(cell) : \
                                                    select_direct_memory<op, false, 0>(cell)
#define CI_MEMORY_GROUP(op) case op: return cell.osize32 ? resolve_direct_memory_group<op, true>(cell) : \
                                                          resolve_direct_memory_group<op, false>(cell)
        switch (cell.opcode) {
            CI_MEMORY(0x00);
            CI_MEMORY(0x01);
            CI_MEMORY(0x02);
            CI_MEMORY(0x03);
            CI_MEMORY(0x08);
            CI_MEMORY(0x09);
            CI_MEMORY(0x0A);
            CI_MEMORY(0x0B);
            CI_MEMORY(0x10);
            CI_MEMORY(0x11);
            CI_MEMORY(0x12);
            CI_MEMORY(0x13);
            CI_MEMORY(0x18);
            CI_MEMORY(0x19);
            CI_MEMORY(0x1A);
            CI_MEMORY(0x1B);
            CI_MEMORY(0x20);
            CI_MEMORY(0x21);
            CI_MEMORY(0x22);
            CI_MEMORY(0x23);
            CI_MEMORY(0x28);
            CI_MEMORY(0x29);
            CI_MEMORY(0x2A);
            CI_MEMORY(0x2B);
            CI_MEMORY(0x30);
            CI_MEMORY(0x31);
            CI_MEMORY(0x32);
            CI_MEMORY(0x33);
            CI_MEMORY(0x38);
            CI_MEMORY(0x39);
            CI_MEMORY(0x3A);
            CI_MEMORY(0x3B);
            CI_MEMORY(0x69);
            CI_MEMORY(0x6B);
            CI_MEMORY(0x84);
            CI_MEMORY(0x85);
            CI_MEMORY(0x86);
            CI_MEMORY(0x87);
            CI_MEMORY(0x88);
            CI_MEMORY(0x89);
            CI_MEMORY(0x8A);
            CI_MEMORY(0x8B);
            CI_MEMORY(0xA0);
            CI_MEMORY(0xA1);
            CI_MEMORY(0xA2);
            CI_MEMORY(0xA3);
            CI_MEMORY_GROUP(0x80);
            CI_MEMORY_GROUP(0x81);
            CI_MEMORY_GROUP(0x82);
            CI_MEMORY_GROUP(0x83);
            CI_MEMORY_GROUP(0xC0);
            CI_MEMORY_GROUP(0xC1);
            CI_MEMORY_GROUP(0xD0);
            CI_MEMORY_GROUP(0xD1);
            CI_MEMORY_GROUP(0xD2);
            CI_MEMORY_GROUP(0xD3);
            CI_MEMORY_GROUP(0xF6);
            CI_MEMORY_GROUP(0xF7);
            CI_MEMORY_GROUP(0xFE);
            CI_MEMORY_GROUP(0xFF);
            case 0xC6: case 0xC7:
                if (cell.subop != 0) return nullptr;
                if (cell.opcode == 0xC6) return select_direct_memory<0xC6, false, 0>(cell);
                return cell.osize32 ? select_direct_memory<0xC7, true, 0>(cell) :
                                      select_direct_memory<0xC7, false, 0>(cell);
            case 0x0F: break;
            default: return nullptr;
        }
#undef CI_MEMORY
#undef CI_MEMORY_GROUP
#define CI_MEMORY_0F(op) case op: return cell.osize32 ? select_direct_memory<0x100 + op, true, 0>(cell) : \
                                                       select_direct_memory<0x100 + op, false, 0>(cell)
        if constexpr (traits::isa686) {
            if (!cell.rep) switch (cell.opcode2) {
                CI_MEMORY_0F(0x40);
                CI_MEMORY_0F(0x41);
                CI_MEMORY_0F(0x42);
                CI_MEMORY_0F(0x43);
                CI_MEMORY_0F(0x44);
                CI_MEMORY_0F(0x45);
                CI_MEMORY_0F(0x46);
                CI_MEMORY_0F(0x47);
                CI_MEMORY_0F(0x48);
                CI_MEMORY_0F(0x49);
                CI_MEMORY_0F(0x4A);
                CI_MEMORY_0F(0x4B);
                CI_MEMORY_0F(0x4C);
                CI_MEMORY_0F(0x4D);
                CI_MEMORY_0F(0x4E);
                CI_MEMORY_0F(0x4F);
                default: break;
            }
        }
        switch (cell.opcode2) {
            CI_MEMORY_0F(0x90);
            CI_MEMORY_0F(0x91);
            CI_MEMORY_0F(0x92);
            CI_MEMORY_0F(0x93);
            CI_MEMORY_0F(0x94);
            CI_MEMORY_0F(0x95);
            CI_MEMORY_0F(0x96);
            CI_MEMORY_0F(0x97);
            CI_MEMORY_0F(0x98);
            CI_MEMORY_0F(0x99);
            CI_MEMORY_0F(0x9A);
            CI_MEMORY_0F(0x9B);
            CI_MEMORY_0F(0x9C);
            CI_MEMORY_0F(0x9D);
            CI_MEMORY_0F(0x9E);
            CI_MEMORY_0F(0x9F);
            CI_MEMORY_0F(0xA3);
            CI_MEMORY_0F(0xAB);
            CI_MEMORY_0F(0xB3);
            CI_MEMORY_0F(0xBB);
            CI_MEMORY_0F(0xA4);
            CI_MEMORY_0F(0xA5);
            CI_MEMORY_0F(0xAC);
            CI_MEMORY_0F(0xAD);
            CI_MEMORY_0F(0xAF);
            CI_MEMORY_0F(0xB0);
            CI_MEMORY_0F(0xB1);
            CI_MEMORY_0F(0xB6);
            CI_MEMORY_0F(0xB7);
            CI_MEMORY_0F(0xBE);
            CI_MEMORY_0F(0xBF);
            CI_MEMORY_0F(0xBC);
            CI_MEMORY_0F(0xBD);
            CI_MEMORY_0F(0xC0);
            CI_MEMORY_0F(0xC1);
            case 0xBA:
                return cell.osize32 ? resolve_direct_memory_group<0x1BA, true>(cell) :
                                      resolve_direct_memory_group<0x1BA, false>(cell);
            default: return nullptr;
        }
#undef CI_MEMORY_0F
    }
}
