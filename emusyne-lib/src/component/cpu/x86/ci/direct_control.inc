template<variants V>
template<u8 Guard, u32 FixedCycles>
void core<V>::direct_cell_probe(decoded_cell &cell, u32 seg, u32 off,
                                u32 size, bool write, bool &prepared) {
    if ((Guard != 2 || off > segd[seg].limit) &&
        (Guard != 0 || direct_ci_raw_eligible(cell, seg, write))) [[likely]] {
#if X86_CI_RAW_SITES
        const u8 *host = write ? host_mmu_raw_write_at(off) : host_mmu_raw_read_at(off);
        // CR2: the first faulting byte on the second page.
        u32 n = 0;
        for (; n + 8 <= size; n += 8)
            (void)ci_fault::load_for_write<u64, false, FixedCycles>(this, &cell, host + n, write);
        if (size - n >= 4) {
            (void)ci_fault::load_for_write<u32, false, FixedCycles>(this, &cell, host + n, write);
            n += 4;
        }
        if (size - n >= 2) {
            (void)ci_fault::load_for_write<u16, false, FixedCycles>(this, &cell, host + n, write);
            n += 2;
        }
        if (n != size)
            (void)ci_fault::load_for_write<u8, false, FixedCycles>(this, &cell, host + n, write);
        return;
#endif
    }
    prepare_direct_ci_exception(cell);
    d.cyc += FixedCycles;
    prepared = true;
    mem_probe(seg, off, size, write);
}

template<variants V>
template<typename T, u8 Guard, bool Stack, bool Staged, u32 FixedCycles>
T core<V>::direct_cell_read(decoded_cell &cell, u32 seg, u32 off, bool &prepared) {
    static_assert(Guard <= 3);
    if constexpr (Guard == 3) {
        static_assert(Stack);
        const auto &ss = segd[SEG_SS];
        const u64 hi = static_cast<u64>(off) + sizeof(T) - 1;
        const bool in_bounds = ss.ed ? off > ss.limit &&
            hi <= (ss.db ? 0xFFFF'FFFFull : 0xFFFFull) : hi <= ss.limit;
        if (ss.valid && in_bounds) [[likely]] {
#if defined(__aarch64__) && (defined(__APPLE__) || defined(__ELF__))
            return ci_fault::load<T, false, FixedCycles>(
                this, &cell, host_mmu_raw_read_at(phys(SEG_SS, off)));
#else
            __builtin_unreachable();
#endif
        }
    } else if (Guard != 2 || off > segd[seg].limit) [[likely]] {
        if (Guard != 0 || direct_ci_raw_eligible(cell, seg, false)) [[likely]] {
#if X86_CI_RAW_SITES
            return ci_fault::load<T, false, FixedCycles>(this, &cell, host_mmu_raw_read_at(off));
#endif
        }
    }
    prepare_direct_ci_exception(cell);
    d.cyc += FixedCycles;
    prepared = true;
    // Flat stacks still have a 4 GiB segment limit.
    if constexpr (Stack) span_chk(seg, off, sizeof(T));
    if constexpr (sizeof(T) == 8) {
        span_chk(seg, off, 8);
        const u32 lo = cached_read<u32, false, false, false, false, false, true>(seg, off);
        const u32 hi = cached_read<u32, false, false, false, false, false, true>(seg, off + 4);
        return T(static_cast<u64>(lo) | (static_cast<u64>(hi) << 32));
    }
    if constexpr (Staged && Guard == 0)
        return staged_stack_read<T>(segd[SEG_SS], off);
    if constexpr (Stack) {
        if (Guard == 1 || Guard == 2 || segd[SEG_SS].db)
            return cached_read<T, false, false, false, true, false, true>(seg, off);
    }
    return cached_read<T, false, false, false, false, false, true>(seg, off);
}

template<variants V>
template<typename T, u8 Guard, bool Stack, u32 FixedCycles>
void core<V>::direct_cell_write(decoded_cell &cell, u32 seg, u32 off, T value, bool &prepared) {
    static_assert(Guard <= 3);
    if constexpr (Guard == 3) {
        static_assert(Stack);
        const auto &ss = segd[SEG_SS];
        const u64 hi = static_cast<u64>(off) + sizeof(T) - 1;
        const bool in_bounds = ss.ed ? off > ss.limit &&
            hi <= (ss.db ? 0xFFFF'FFFFull : 0xFFFFull) : hi <= ss.limit;
        const bool writable = !(traits::isa386 && (regs.CR0 & 1) && !regs.F.VM) || ss.wr;
        if (ss.valid && in_bounds && writable) [[likely]] {
#if defined(__aarch64__) && (defined(__APPLE__) || defined(__ELF__))
            const u32 linear = phys(SEG_SS, off);
            ci_fault::store<T, false, FixedCycles>(this, &cell,
                                                  host_mmu_raw_write_at(linear), value);
            return;
#else
            __builtin_unreachable();
#endif
        }
    } else if (Guard != 2 || off > segd[seg].limit) [[likely]] {
        if (Guard != 0 || direct_ci_raw_eligible(cell, seg, true)) [[likely]] {
#if X86_CI_RAW_SITES
            ci_fault::store<T, false, FixedCycles>(this, &cell, host_mmu_raw_write_at(off), value);
            return;
#endif
        }
    }
    prepare_direct_ci_exception(cell);
    d.cyc += FixedCycles;
    prepared = true;
    // Flat stacks still have a 4 GiB segment limit.
    if constexpr (Stack) span_chk(seg, off, sizeof(T));
    if constexpr (sizeof(T) == 8) {
        mem_probe(seg, off, 8, true);
        cached_write<u32, false, false, false, false, false, true>(seg, off, u32(value));
        cached_write<u32, false, false, false, false, false, true>(seg, off + 4, u32(value >> 32));
        return;
    }
    if constexpr (Stack) {
        if (Guard == 1 || Guard == 2 || segd[SEG_SS].db) {
            cached_write<T, false, false, false, true, false, true>(seg, off, value);
            return;
        }
    }
    cached_write<T, false, false, false, false, false, true>(seg, off, value);
}

template<variants V>
template<u16 Code, bool Osize32, bool Memory, u8 Subop, u8 Guard>
X86_PRESERVE_NONE void core<V>::cached_control(core *cpu, decoded_cell *cell) {
    constexpr bool conditional = (Code >= 0x70 && Code <= 0x7F) ||
                                (Code >= 0x180 && Code <= 0x18F);
    constexpr bool loop = Code >= 0xE0 && Code <= 0xE3;
    constexpr bool relative = conditional || loop || Code == 0xE8 ||
                             Code == 0xE9 || Code == 0xEB;
    constexpr bool push = (Code >= 0x50 && Code <= 0x57) ||
                         Code == 0x68 || Code == 0x6A || Code == 0x9C ||
                         (Code == 0xFF && Subop == 6);
    constexpr bool pop = Code >= 0x58 && Code <= 0x5F;
    constexpr bool call = Code == 0xE8 || (Code == 0xFF && Subop == 2);
    constexpr bool ret = Code == 0xC2 || Code == 0xC3;
    constexpr bool stack = push || pop || call || ret || Code == 0x60 || Code == 0x61 ||
                           Code == 0xC8 || Code == 0xC9 || Code == 0x8F || Code == 0x9D;
    using T = std::conditional_t<Osize32, u32, u16>;
    constexpr u32 width = sizeof(T);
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
    const u32 next_eip = cpu->segd[SEG_CS].db ? entry_eip + cell->length :
        (entry_eip & 0xFFFF0000u) | static_cast<u16>(entry_eip + cell->length);
    u32 result_eip = next_eip;
    bool prepared = false;
    const bool ss32 = Guard == 1 || Guard == 2 || cpu->segd[SEG_SS].db;
    auto stack_step = [&](u32 value, i32 delta) __attribute__((always_inline)) {
        return ss32 ? value + delta :
            (value & 0xFFFF0000u) | static_cast<u16>(value + delta);
    };
    auto offset = [&](u32 value) __attribute__((always_inline)) {
        return ss32 ? value : static_cast<u16>(value);
    };
    auto stack_read = [&]<bool Staged = false>(u32 esp) __attribute__((always_inline)) -> T {
        return cpu->template direct_cell_read<T, Guard, true, Staged>(
            *cell, SEG_SS, offset(esp), prepared);
    };
    auto stack_write = [&](u32 esp, T value) __attribute__((always_inline)) {
        cpu->template direct_cell_write<T, Guard, true>(
            *cell, SEG_SS, offset(esp), value, prepared);
    };
    auto push_value = [&](T value) __attribute__((always_inline)) {
        const u32 esp = stack_step(cpu->regs.ESP, -static_cast<i32>(width));
        stack_write(esp, value);
        cpu->regs.ESP = esp;
    };
    const auto &ea = cell->ea;
    const u32 segment = cell->seg_override < 0 ? static_cast<u32>(ea.default_seg) :
                                                static_cast<u32>(cell->seg_override);
    auto ea_offset = [&]() __attribute__((always_inline)) {
        u32 off = static_cast<u32>(ea.displacement);
        if (ea.base != 0xFF) off += ci_scalar_reg<u32>(cpu->regs, ea.base);
        if (ea.index != 0xFF) off += ci_scalar_reg<u32>(cpu->regs, ea.index) << ea.scale;
        if (!cell->asize32) off &= 0xFFFF;
        return off;
    };
    auto read_rm = [&]() __attribute__((always_inline)) -> T {
        if constexpr (Memory)
            return cpu->template direct_cell_read<T, Guard, false, false>(
                *cell, segment, ea_offset(), prepared);
        else return ci_scalar_reg<T>(cpu->regs, cell->modrm & 7);
    };

    if constexpr (relative) {
        bool taken = true;
        if constexpr (conditional) {
#if defined(PC_CI_RUNTIME_PROFILES)
            if (cpu->flag_profile) [[unlikely]] {
                constexpr u32 c = (Code >> 1) & 7;
                constexpr u8 masks[]{FP_OF, FP_CF, FP_ZF, FP_CF | FP_ZF, FP_SF, FP_PF,
                                     FP_SF | FP_OF, FP_ZF | FP_SF | FP_OF};
                constexpr flag_consumer consumers[]{flag_consumer::jcc_o, flag_consumer::jcc_b,
                    flag_consumer::jcc_e, flag_consumer::jcc_be, flag_consumer::jcc_s,
                    flag_consumer::jcc_p, flag_consumer::jcc_l, flag_consumer::jcc_le};
                cpu->flag_profile->read(masks[c], consumers[c]);
            }
#endif

            taken = cc_taken(cpu->regs.F, Code & 15);
        }
        if constexpr (loop) {
            if constexpr (Code != 0xE3) {
                if (cell->asize32) --cpu->regs.ECX;
                else --cpu->regs.CX;
            }
            const bool zero = cell->asize32 ? cpu->regs.ECX == 0 : cpu->regs.CX == 0;
            taken = Code == 0xE3 ? zero : !zero;
            if constexpr (Code == 0xE0 || Code == 0xE1) {
#if defined(PC_CI_RUNTIME_PROFILES)
                if (cpu->flag_profile) [[unlikely]]
                    cpu->flag_profile->read(FP_ZF, flag_consumer::loop);
#endif

                taken &= Code == 0xE0 ? !cpu->regs.F.ZF : cpu->regs.F.ZF;
            }
        }
        constexpr bool short_disp = (Code >= 0x70 && Code <= 0x7F) || loop || Code == 0xEB;
        const i32 displacement = short_disp ? static_cast<i8>(cell->immediate0) :
                                 Osize32 ? static_cast<i32>(cell->immediate0) :
                                           static_cast<i16>(cell->immediate0);
        if (taken) result_eip = Osize32 ? next_eip + displacement :
            static_cast<u16>(next_eip + displacement);
        if constexpr (call) push_value(static_cast<T>(Osize32 ? entry_eip + cell->length : next_eip));
    } else if constexpr (push) {
        T value;
        if constexpr (Code >= 0x50 && Code <= 0x57) value = ci_scalar_reg<T>(cpu->regs, Code & 7);
        else if constexpr (Code == 0x68) value = static_cast<T>(cell->immediate0);
        else if constexpr (Code == 0x6A) value = static_cast<T>(static_cast<i8>(cell->immediate0));
        else if constexpr (Code == 0x9C) {
            if (cpu->regs.F.VM && cpu->regs.F.IOPL < 3) [[unlikely]] {
                cpu->prepare_direct_ci_exception(*cell);
                cpu->fault(13);
            }
#if defined(PC_CI_RUNTIME_PROFILES)
            if (cpu->flag_profile) [[unlikely]]
                cpu->flag_profile->read(FP_ALL, flag_consumer::materialize);
#endif

            value = Osize32 ? (cpu->regs.F.pack() & traits::eflags_mask32) | 2u : cpu->fget16();
        } else value = read_rm();
        push_value(value);
    } else if constexpr (pop) {
        const T value = stack_read(cpu->regs.ESP);
        cpu->regs.ESP = stack_step(cpu->regs.ESP, width);
        ci_scalar_reg<T>(cpu->regs, Code & 7, value); // POP [E]SP overrides the stepped pointer.
    } else if constexpr (Code == 0x8F) {
        u32 destination = 0;
        if constexpr (Memory) {
            destination = ea_offset();
            if (cell->asize32 && ea.base == 4) destination += width;
        }
        const T value = stack_read.template operator()<true>(cpu->regs.ESP);
        const u32 esp = stack_step(cpu->regs.ESP, width);
        if constexpr (Memory)
            cpu->template direct_cell_write<T, Guard, false>(
                *cell, segment, destination, value, prepared);
        cpu->regs.ESP = esp;
        if constexpr (!Memory) ci_scalar_reg<T>(cpu->regs, cell->modrm & 7, value);
    } else if constexpr (ret) {
        const T target = stack_read.template operator()<true>(cpu->regs.ESP);
        const u32 adjustment = width + (Code == 0xC2 ? static_cast<u16>(cell->immediate0) : 0u);
        cpu->regs.ESP = stack_step(cpu->regs.ESP, adjustment);
        result_eip = target;
    } else if constexpr (Code == 0xFF) {
        static_assert(Subop == 2 || Subop == 4);
        const T target = read_rm();
        if constexpr (call) push_value(static_cast<T>(next_eip));
        result_eip = target;
    } else if constexpr (Code == 0x60) {
        const u32 base = stack_step(cpu->regs.ESP, -static_cast<i32>(8 * width));
        // Pentium writes the frame bottom-up, with entry ESP and GPRs unchanged
        // until all eight stores succeed. Earlier successful stores survive #PF.
        for (u32 n = 0; n < 8; ++n)
            stack_write(stack_step(base, n * width), ci_scalar_reg<T>(cpu->regs, 7 - n));
        cpu->regs.ESP = base;
    } else if constexpr (Code == 0x61) {
        u32 esp = cpu->regs.ESP;
        // Partial POPA register retirement is architectural; ESP remains at entry
        // until the final read. Even the discarded ESP slot must be read.
        for (u32 n = 0; n < 8; ++n) {
            const T value = stack_read.template operator()<true>(esp);
            esp = stack_step(esp, width);
            if (n != 3) ci_scalar_reg<T>(cpu->regs, 7 - n, value);
        }
        cpu->regs.ESP = esp;
    } else if constexpr (Code == 0xC9) {
        u32 esp = ss32 ? cpu->regs.EBP :
            (cpu->regs.ESP & 0xFFFF0000u) | cpu->regs.BP;
        const T value = stack_read.template operator()<true>(esp);
        cpu->regs.ESP = stack_step(esp, width);
        ci_scalar_reg<T>(cpu->regs, 5, value);
    } else if constexpr (Code == 0xC8) {
        const u16 locals = static_cast<u16>(cell->immediate0);
        const u32 level = static_cast<u32>(cell->ea.displacement) & 31;
        u32 esp = cpu->regs.ESP;
        // expand-down SS: the final offset still has to be above the limit
        if constexpr (Guard == 0 || Guard == 2) if (locals && !cpu->segd[SEG_SS].flat) {
            const u32 final = offset(stack_step(esp, -static_cast<i32>(width * (level + 1) + locals)));
            if (Guard == 0 || final <= cpu->segd[SEG_SS].limit) {
                cpu->prepare_direct_ci_exception(*cell);
                prepared = true;
                cpu->span_chk(SEG_SS, final, 1);
            }
        }
        auto temp_push = [&](T value) __attribute__((always_inline)) {
            esp = stack_step(esp, -static_cast<i32>(width));
            stack_write(esp, value);
        };
        temp_push(ci_scalar_reg<T>(cpu->regs, 5));
        const T frame = static_cast<T>(esp);
        if (level) {
            // The nested frame walk steps EBP at the stack size, not the operand size
            // (Intel SDM ENTER): a 16-bit ENTER on a 32-bit stack reads [EBP - 2n].
            u32 source_bp = cpu->regs.EBP;
            for (u32 n = 1; n < level; ++n) {
                source_bp = stack_step(source_bp, -static_cast<i32>(width));
                temp_push(stack_read(source_bp));
            }
            temp_push(frame);
        }
        cpu->regs.ESP = stack_step(esp, -static_cast<i32>(locals));
        ci_scalar_reg<T>(cpu->regs, 5, frame);
    } else if constexpr (Code == 0x9D) {
        if (cpu->regs.F.VM && cpu->regs.F.IOPL < 3) [[unlikely]] {
            cpu->prepare_direct_ci_exception(*cell);
            cpu->fault(13);
        }
        const T value = stack_read(cpu->regs.ESP);
        // A 16-bit POPF writes only the low word; AC/ID and the rest of the high word are untouched.
        u32 writable = Osize32 ? traits::eflags_mask32 : (traits::eflags_mask32 & 0xFFFFu);
        if (cpu->regs.CR0 & 1) {
            if (cpu->cpl() != 0) writable &= ~0x3000u;
            if (cpu->cpl() > cpu->regs.F.IOPL) writable &= ~0x200u;
        }
        cpu->regs.ESP = stack_step(cpu->regs.ESP, width);
        cpu->regs.F.update(value, writable);
        cpu->native_mask_refresh();
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->overwrite(FP_ALL);
#endif

        if (cpu->regs.F.RF) cpu->rf_pending_clear = true;
        cpu->request_pending_interrupt_boundary();
    } else static_assert(Code == 0, "unhandled direct control operation");

    if (prepared) [[unlikely]] {
        cpu->regs.EIP = result_eip;
        if (cpu->finish_direct_ci_memory(*cell, true, false)) return;
    } else {
        cpu->regs.EIP = result_eip;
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
typename core<V>::cached_insfunc core<V>::select_direct_control(decoded_cell_build &cell) {
    constexpr bool push = (Code >= 0x50 && Code <= 0x57) || Code == 0x68 || Code == 0x6A ||
                         Code == 0x9C || (Code == 0xFF && (Subop == 6 || Subop == 2)) || Code == 0xE8;
    constexpr bool writes = push || Code == 0x60 || Code == 0xC8 || (Code == 0x8F && Memory);
    constexpr bool stack = (Code >= 0x50 && Code <= 0x61) || Code == 0x68 || Code == 0x6A ||
                          Code == 0x8F || Code == 0x9C || Code == 0x9D || Code == 0xC2 ||
                          Code == 0xC3 || Code == 0xC8 || Code == 0xC9 || Code == 0xE8 ||
                          (Code == 0xFF && Subop != 4);
    const auto bind = [&]<u8 Guard>() -> cached_insfunc {
        if constexpr (push) if (cached_guard_observer) cached_guard_observer[Guard]++;
        return &core::template cached_control<Code, Osize32, Memory, Subop, Guard>;
    };
    constexpr bool stack_read = stack && (!push && Code != 0x60);
    u32 reads = stack_read ? 1u << SEG_SS : 0;
    u32 stores = writes && (Code != 0x8F) ? 1u << SEG_SS : 0;
    if constexpr (Memory) {
        const u32 seg = cell.seg_override < 0 ? static_cast<u32>(cell.ea.default_seg) :
                                               static_cast<u32>(cell.seg_override);
        if constexpr (Code == 0x8F) stores |= 1u << seg;
        else reads |= 1u << seg;
    }
#if defined(PC_CI_RAW_ONLY)
    if constexpr (ci_fault::raw_sites_available && (stack || Memory)) {
        if (add_ci_flat_host_mmu_guard(cell, reads, stores, stack ? NSM_SS32 : 0))
            return bind.template operator()<1>();
        if (add_ci_ed_host_mmu_guard(cell, reads, stores, stack ? NSM_SS32 : 0))
            return bind.template operator()<2>();
        constexpr bool simple_stack = (Code >= 0x50 && Code <= 0x5F) ||
                                      Code == 0x68 || Code == 0x6A;
        if constexpr (simple_stack)
            if (add_ci_host_mmu_guard(cell)) return bind.template operator()<3>();
    }
#endif
    return bind.template operator()<0>();
}

template<variants V>
typename core<V>::cached_insfunc core<V>::resolve_control_exec(decoded_cell_build &cell) {
    if constexpr (!(traits::timing_p5 || traits::timing_p6)) return nullptr;
    else {
        if (cell.has_lock) return nullptr;
#define CI_CONTROL(op) case op: return cell.osize32 ? select_direct_control<op, true, false, 0>(cell) : \
                                                    select_direct_control<op, false, false, 0>(cell)
#define CI_CONTROL_EIGHT(base) CI_CONTROL(base); CI_CONTROL(base+1); CI_CONTROL(base+2); CI_CONTROL(base+3); \
    CI_CONTROL(base+4); CI_CONTROL(base+5); CI_CONTROL(base+6); CI_CONTROL(base+7)
#define CI_CONTROL_RM(op, sub) \
    if (cell.osize32) return cell.ea.is_reg ? select_direct_control<op, true, false, sub>(cell) : \
                                            select_direct_control<op, true, true, sub>(cell); \
    return cell.ea.is_reg ? select_direct_control<op, false, false, sub>(cell) : \
                           select_direct_control<op, false, true, sub>(cell)
        switch (cell.opcode) {
            CI_CONTROL_EIGHT(0x50); CI_CONTROL_EIGHT(0x58);
            CI_CONTROL_EIGHT(0x70); CI_CONTROL_EIGHT(0x78);
            CI_CONTROL(0x60); CI_CONTROL(0x61); CI_CONTROL(0x68); CI_CONTROL(0x6A);
            CI_CONTROL(0x9C); CI_CONTROL(0x9D); CI_CONTROL(0xC2); CI_CONTROL(0xC3);
            CI_CONTROL(0xC8); CI_CONTROL(0xC9); CI_CONTROL(0xE0); CI_CONTROL(0xE1);
            CI_CONTROL(0xE2); CI_CONTROL(0xE3); CI_CONTROL(0xE8); CI_CONTROL(0xE9); CI_CONTROL(0xEB);
            case 0x8F:
                if (cell.subop != 0) return nullptr;
                CI_CONTROL_RM(0x8F, 0);
            case 0xFF:
                switch (cell.subop) {
                    case 2: { CI_CONTROL_RM(0xFF, 2); }
                    case 4: { CI_CONTROL_RM(0xFF, 4); }
                    case 6: { CI_CONTROL_RM(0xFF, 6); }
                    default: return nullptr;
                }
            case 0x0F:
                switch (0x100u + cell.opcode2) {
                    CI_CONTROL_EIGHT(0x180); CI_CONTROL_EIGHT(0x188);
                    default: return nullptr;
                }
            default: return nullptr;
        }
#undef CI_CONTROL_RM
#undef CI_CONTROL_EIGHT
#undef CI_CONTROL
    }
}
