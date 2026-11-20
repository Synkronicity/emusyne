template<variants V>
bool core<V>::finish_direct_ci_string(decoded_cell &cell, bool prepared, u32 elapsed,
                                     bool budget_end, bool repeat) {
    if (!prepared) prepare_direct_ci_exception(cell);
    d.string_op = true;
    d.cyc = cell.rep ? elapsed / instruction_tick_scale : elapsed;
    d.rep_budget_end = budget_end;
    if (!repeat) advance_decoded_eip(cell.length);
    u32 consumed;
    if (cached_post_instruction_fault_possible()) {
        consumed = finish_cached_instruction(false, &cell);
    } else {
        consumed = cell.rep ? elapsed : cell.modeled_cycles;
#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_MEMORY_TIMING)
        note_ci_profile_retire(cell.opcode, cell.opcode2);
#endif

        clear_access_cpl();
        virtual_end() = budget_end;
    }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (ci_watch_active) [[unlikely]]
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
        const u32 retired = region ? region->sites[slot].local_retired + 1 : slot + 1;
        assert(retired >= cached_chain_settled_cells);
        cached_chain_retired += retired - cached_chain_settled_cells;
        cached_chain_settled_cells = 0;
#endif
        cached_chain_settled_cycles = 0;
        executing_cell = nullptr;
        return true;
    }
    if (cell.rep && consumed > cell.modeled_cycles) {
        *cached_chain_master_cycles += consumed - cell.modeled_cycles;
    }
    executing_cell = nullptr;
    return false;
}

template<variants V>
template<u8 Code, bool Osize32, bool Asize32, u8 Rep, u8 Guard>
X86_PRESERVE_NONE void core<V>::cached_string(core *cpu, decoded_cell *cell) {
    constexpr u8 kind = Code & 0xFE;
    constexpr bool movs = kind == 0xA4, cmps = kind == 0xA6, stos = kind == 0xAA;
    constexpr bool lods = kind == 0xAC, scas = kind == 0xAE;
    constexpr bool ins = kind == 0x6C, outs = kind == 0x6E;
    constexpr bool source = movs || cmps || lods || outs;
    constexpr bool destination = !lods && !outs;
    constexpr bool writes = movs || stos || ins;
    using T = std::conditional_t<!(Code & 1), u8, std::conditional_t<Osize32, u32, u16>>;
    using A = std::conditional_t<Asize32, u32, u16>;
    constexpr u32 width = sizeof(T);
    constexpr u32 legacy = movs ? 17 : cmps ? 22 : stos                              ? 10 : lods                              ? 12 : scas                              ? 15 : 8;
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->begin_instruction();
#endif

#if defined(X86_SLOW_PROFILE)
    cpu->note_slow_ci(cell);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    cpu->note_ctrans_ci_cell(Code);
#endif
    const u32 entry = cpu->decoded_cell_eip(*cell);
    cpu->regs.EIP = entry;
    const u32 next_eip = cpu->segd[SEG_CS].db ? entry + cell->length :
        (entry & 0xFFFF0000u) | u16(entry + cell->length);
    const u32 src_seg = cell->seg_override < 0 ? static_cast<u32>(SEG_DS) : u32(cell->seg_override);
    const u32 iteration = Rep ? cell->modeled_cycles : legacy;
    const i32 delta = cpu->regs.F.DF ? -static_cast<i32>(width) : static_cast<i32>(width);
    u32 elapsed = decoded_prefix_cycles(*cell);
    bool prepared = false, budget_end = false, repeat = false;
    auto prepare = [&]() __attribute__((always_inline)) {
        if (!prepared) {
            cpu->prepare_direct_ci_exception(*cell);
            cpu->d.string_op = true;
            prepared = true;
        }
        cpu->d.cyc = Rep ? elapsed / cpu->instruction_tick_scale : elapsed;
    };
    auto get = [&](u32 r) __attribute__((always_inline)) -> u32 {
        return ci_scalar_reg<A>(cpu->regs, r);
    };
    auto advance = [&](u32 r, i32 amount) __attribute__((always_inline)) {
        ci_scalar_reg<A>(cpu->regs, r, A(get(r) + amount));
    };
    auto raw_eligible = [&](u32 seg, u32 off, bool write) __attribute__((always_inline)) {
        if constexpr (Guard == 1) return true;
        if constexpr (Guard == 2) {
            return off > cpu->segd[seg].limit;
        }
        return cpu->direct_ci_raw_eligible(*cell, seg, write);
    };
    auto read = [&](u32 seg, u32 off) __attribute__((always_inline)) -> T {
        if (raw_eligible(seg, off, false)) [[likely]] {
#if X86_CI_RAW_SITES
            return ci_fault::load<T, Rep != 0>(cpu, cell, cpu->host_mmu_raw_read_at(off), elapsed);
#endif
        }
        prepare();
        return cpu->template cached_read<T, false, false, false, false, false, true>(seg, off);
    };
    auto write = [&](u32 off, T value) __attribute__((always_inline)) -> bool {
        if (raw_eligible(SEG_ES, off, true)) [[likely]] {
#if defined(__aarch64__) && (defined(__APPLE__) || defined(__ELF__))
            if (ci_fault::store_with_exit<T, Rep != 0>(
                    cpu, cell, cpu->host_mmu_raw_write_at(off), value, elapsed)) [[unlikely]]
                return true;
            return false;
#elif X86_CI_RAW_SITES
            ci_fault::store<T, Rep != 0>(cpu, cell, cpu->host_mmu_raw_write_at(off), value, elapsed);
            return false;
#endif
        }
        prepare(); cpu->template cached_write<T, false, false, false, false, false, true>(SEG_ES, off, value);
        return false;
    };
    if constexpr (ins || outs) {
        if ((cpu->regs.CR0 & 1) && (cpu->regs.F.VM || cpu->cpl() > cpu->regs.F.IOPL)) [[unlikely]] {
            prepare();
            if (!cpu->io_permitted(cpu->regs.DX, width)) cpu->fault(13);
        }
    }
    u32 budget = rep_count_unbounded;
    if constexpr (Rep) {
        elapsed = 0;
        if (cpu->rep_master_cycles && iteration) {
            const i64 event = cpu->rep_next_event ? *cpu->rep_next_event : -1;
            const u64 deadline = event >= 0 ? static_cast<u64>(event) : cpu->rep_fallback_deadline;
            const u64 current = *cpu->rep_master_cycles + (cpu->native_executing ?
                cpu->native_settle_prefix : cpu->cached_block_cycles_before(cell));
            const u64 remaining = deadline > current ? deadline - current : 0;
            u64 count = remaining / iteration + (remaining % iteration != 0);
            if (!count) count = 1;
            budget = count >= rep_count_unbounded ? rep_count_unbounded - 1 : static_cast<u32>(count);
        }
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->ci_profile) [[unlikely]]
            cpu->ci_profile->note_rep_begin(Code, cpu->segd[SEG_CS].base + entry,
                                            get(1), budget, rep_count_unbounded);
#endif

    }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if constexpr (cmps && Rep) if (cpu->rep_dbg_log) [[unlikely]]
        fprintf(stderr, "[cmps %c entry] op=%02x ecx=%08x esi=%08x edi=%08x fl=%08x\n",
                cpu->rep_dbg_side, Code, cpu->regs.ECX, cpu->regs.ESI, cpu->regs.EDI, cpu->regs.F.pack());
#endif
    for (;;) {
        if (prepared && cpu->d.gp_after) [[unlikely]] {
            if constexpr (Rep) advance(1, -1);
            break;
        }
        if constexpr (Rep) if (!get(1)) break;
        u32 batched = 0;
        bool committed_exit = false;
        if constexpr (Rep && Asize32 && (movs || stos)) {
            if (cpu->string_batch_enabled && delta > 0 && cpu->fast_ram &&
                (!movs || cpu->segd[src_seg].flat) && cpu->segd[SEG_ES].flat_write) {
                u32 count = (4096u - (get(7) & 4095u)) / width;
                if constexpr (movs) count = std::min(count, (4096u - (get(6) & 4095u)) / width);
                count = std::min(count, std::min(get(1), budget));
                if (count >= 2) {
                    const bool raw = raw_eligible(SEG_ES, get(7), true) &&
                        (!movs || raw_eligible(src_seg, get(6), false));
                    if (raw) {
#if defined(__aarch64__) && (defined(__APPLE__) || defined(__ELF__))
                        const u32 dst_off = get(7);
                        auto *dst = cpu->host_mmu_raw_write_at(dst_off);
                        const auto *src = movs ? cpu->host_mmu_raw_read_at(get(6)) : nullptr;
                        const T acc = ci_scalar_reg<T>(cpu->regs, 0);
                        // Sequential copy preserves overlap.
                        for (u32 n = 0; n < count; ++n) {
                            T value = acc;
                            if constexpr (movs)
                                value = ci_fault::load<T, true, 0, true>(
                                    cpu, cell, src + n * width, elapsed, n);
                            if (ci_fault::store_with_exit<T, true, 0, true>(
                                    cpu, cell, dst + n * width, value, elapsed, n)) [[unlikely]] {
                                count = n + 1;
                                committed_exit = true;
                                break;
                            }
                        }
                        const u32 bytes = count * width;
                        if constexpr (movs) advance(6, bytes);
                        advance(7, bytes); advance(1, -static_cast<i32>(count));
                        batched = count;
#if defined(PC_CI_RUNTIME_PROFILES)
                        if (cpu->ci_profile) [[unlikely]] {
                            cpu->ci_profile->string_batch_calls++;
                            cpu->ci_profile->string_batch_iterations += count;
                            cpu->ci_profile->string_batch_bytes += bytes;
                        }
#endif
#elif X86_CI_RAW_SITES
                        const u32 dst_off = get(7), bytes = count * width;
                        auto *dst = cpu->host_mmu_raw_write_at(dst_off);
                        const auto *src = movs ? cpu->host_mmu_raw_read_at(get(6)) : nullptr;
                        const T acc = ci_scalar_reg<T>(cpu->regs, 0);
                        for (u32 n = 0; n < count; ++n) {
                            T value = acc;
                            if constexpr (movs) value = ci_fault::load<T, true>(cpu, cell, src + n * width, elapsed);
                            ci_fault::store<T, true>(cpu, cell, dst + n * width, value, elapsed);
                        }
                        if constexpr (movs) advance(6, bytes);
                        advance(7, bytes); advance(1, -i32(count));
                        batched = count;
#if defined(PC_CI_RUNTIME_PROFILES)
                        if (cpu->ci_profile) [[unlikely]] {
                            cpu->ci_profile->string_batch_calls++;
                            cpu->ci_profile->string_batch_iterations += count;
                            cpu->ci_profile->string_batch_bytes += bytes;
                        }
#endif
#endif
                    } else {
                        prepare(); cpu->rep_count = budget;
                        if constexpr (movs) batched = cpu->template batch_rep_movs<T>(src_seg);
                        else batched = cpu->template batch_rep_stos<T>(ci_scalar_reg<T>(cpu->regs, 0));
                    }
                }
            }
        }
        if (!batched) {
            T value{};
            if constexpr (source) {
                value = read(src_seg, get(6));
                if constexpr (width > 1) if (prepared && cpu->d.abort_now) [[unlikely]] {
                    advance(6, delta); break;
                }
            }
            if constexpr (movs) committed_exit = write(get(7), value);
            else if constexpr (stos)
                committed_exit = write(get(7), ci_scalar_reg<T>(cpu->regs, 0));
            else if constexpr (lods) ci_scalar_reg<T>(cpu->regs, 0, value);
            else if constexpr (cmps || scas) {
                const T rhs = read(SEG_ES, get(7));
                if constexpr (width > 1) if (prepared && cpu->d.abort_now) [[unlikely]] {
                    if constexpr (cmps) advance(6, delta);
                    advance(7, delta); break;
                }
                const T lhs = cmps ? value : ci_scalar_reg<T>(cpu->regs, 0);
                const auto result = cpu->template calculate_alu<T>(ALU_cmp, lhs, rhs);
                cpu->commit_alu_flags(result, ALU_cmp, FP_ALL, cpu->regs.F);
            } else if constexpr (ins) {
                // Destination validation must precede the irreversible port read.
                prepare();
                auto dst = cpu->template resolve_write<T, false, false, true>(SEG_ES, get(7));
                cpu->regs.EIP = next_eip;
                const u32 published = cpu->publish_call_out_clock(cell);
                if constexpr (width == 1) value = cpu->io_r8(cpu->regs.DX);
                else if constexpr (width == 2) value = cpu->io_r16(cpu->regs.DX);
                else value = cpu->io_r32(cpu->regs.DX);
                cpu->retract_call_out_clock(published);
                cpu->regs.EIP = entry;
                cpu->commit_rmw(dst, value);
            } else if constexpr (outs) {
                cpu->regs.EIP = next_eip;
                const u32 published = cpu->publish_call_out_clock(cell);
                if constexpr (width == 1) cpu->io_w8(cpu->regs.DX, value);
                else if constexpr (width == 2) cpu->io_w16(cpu->regs.DX, value);
                else cpu->io_w32(cpu->regs.DX, value);
                cpu->retract_call_out_clock(published);
                cpu->regs.EIP = entry;
            }
            if constexpr (Rep) advance(1, -1);
            if constexpr (source) advance(6, delta);
            if constexpr (destination) advance(7, delta);
            batched = 1;
        }
        elapsed += batched * iteration;
        if (budget != rep_count_unbounded) budget = batched < budget ? budget - batched : 0;
        if (committed_exit) [[unlikely]] {
            budget_end = true;
            repeat = Rep && get(1) != 0;
            break;
        }
        if constexpr (outs) if (cpu->guest_reset_pending) break;
        if constexpr (!Rep) break;
        bool again = true;
        if constexpr (cmps || scas) {
#if defined(PC_CI_RUNTIME_PROFILES)
            if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->read(FP_ZF, flag_consumer::rep);
#endif

            again = Rep == 0xF3 ? static_cast<bool>(cpu->regs.F.ZF) : !cpu->regs.F.ZF;
        }
        if (!budget) { budget_end = true; repeat = again && get(1) != 0; break; }
        if (!again) break;
    }
    if constexpr (Rep) { if (!elapsed) elapsed = iteration; }
    else ++elapsed;
#if defined(PC_CI_RUNTIME_PROFILES)
    if constexpr (Rep) if (cpu->ci_profile) [[unlikely]]
        cpu->ci_profile->note_rep_end(get(1), budget_end, prepared && cpu->d.abort_now);
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if constexpr (cmps && Rep) if (cpu->rep_dbg_log) [[unlikely]]
        fprintf(stderr, "[cmps %c exit ] op=%02x ecx=%08x esi=%08x edi=%08x fl=%08x\n",
                cpu->rep_dbg_side, Code, cpu->regs.ECX, cpu->regs.ESI, cpu->regs.EDI, cpu->regs.F.pack());
#endif
    if (prepared || budget_end) [[unlikely]] {
        if (cpu->finish_direct_ci_string(*cell, prepared, elapsed, budget_end, repeat)) return;
    } else {
        cpu->regs.EIP = next_eip;
        const u32 consumed = Rep ? elapsed : cell->modeled_cycles;
#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_MEMORY_TIMING)
        cpu->note_ci_profile_retire(Code, cell->opcode2);
#endif

        if constexpr (Rep) if (consumed > cell->modeled_cycles) {
            *cpu->cached_chain_master_cycles += consumed - cell->modeled_cycles;
        }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (cpu->ci_watch_active) [[unlikely]]
            cpu->ci_value_watch(cell, entry);
#endif
    }
    decoded_cell *next = cell + 1;
    [[clang::musttail]] return X86_CI_CELL_TARGET(cpu, next)(cpu, next);
}

template<variants V> template<u8 Code, bool Osize32, bool Asize32, u8 Rep>
typename core<V>::cached_insfunc core<V>::select_direct_string(decoded_cell_build &cell) {
    constexpr u8 kind = Code & 0xFE;
    constexpr bool source = kind == 0xA4 || kind == 0xA6 || kind == 0xAC || kind == 0x6E;
    constexpr bool read_dest = kind == 0xA6 || kind == 0xAE;
    constexpr bool write_dest = kind == 0xA4 || kind == 0xAA || kind == 0x6C;
#if defined(PC_CI_RAW_ONLY)
    if constexpr (ci_fault::raw_sites_available) {
        const u32 seg = cell.seg_override < 0 ? static_cast<u32>(SEG_DS) : u32(cell.seg_override);
        if (add_ci_flat_host_mmu_guard(cell, (source ? 1u << seg : 0) | (read_dest ? 1u << SEG_ES : 0),
                                       write_dest ? 1u << SEG_ES : 0))
            return &core::template cached_string<Code, Osize32, Asize32, Rep, 1>;
        // Win9x's ordinary data segments are often expand-down with base zero.
        if (!cell.force_checked && !(cell.prefix_cycles & decoded_cell_checked_write) &&
            extended_mode_key_enabled && software_mmu_enabled &&
            cpl() == 3) {
            u64 required = NSM_PG | NSM_HOST_MMU | NSM_AC_OFF;
            if constexpr (source) required |= NSM_ED0 << seg;
            if constexpr (read_dest) required |= NSM_ED0 << SEG_ES;
            if constexpr (write_dest) required |= (NSM_ED0 | NSM_EDW0) << SEG_ES;
            if ((native_capability_compute() & required) == required) {
                cell.ci_required_mask |= required;
                return &core::template cached_string<Code, Osize32, Asize32, Rep, 2>;
            }
        }
    }
#endif
    return &core::template cached_string<Code, Osize32, Asize32, Rep, 0>;
}

template<variants V> template<u8 Code, bool Osize32, bool Asize32>
typename core<V>::cached_insfunc core<V>::select_direct_string_rep(decoded_cell_build &cell) {
    switch (cell.rep) {
        case 0xF2: return select_direct_string<Code, Osize32, Asize32, 0xF2>(cell);
        case 0xF3: return select_direct_string<Code, Osize32, Asize32, 0xF3>(cell);
        default: return select_direct_string<Code, Osize32, Asize32, 0>(cell);
    }
}

template<variants V>
typename core<V>::cached_insfunc core<V>::resolve_string_exec(decoded_cell_build &cell) {
    if constexpr (!(traits::timing_p5 || traits::timing_p6)) return nullptr;
    else {
        if (cell.has_lock) return nullptr;
#define CI_STRING(op) case op: \
    if ((op & 1) && cell.osize32) return cell.asize32 ? select_direct_string_rep<op,true,true>(cell) : \
                                                      select_direct_string_rep<op,true,false>(cell); \
    return cell.asize32 ? select_direct_string_rep<op,false,true>(cell) : \
                         select_direct_string_rep<op,false,false>(cell)
        switch (cell.opcode) {
            CI_STRING(0xA4); CI_STRING(0xA5); CI_STRING(0xA6); CI_STRING(0xA7);
            CI_STRING(0xAA); CI_STRING(0xAB); CI_STRING(0xAC); CI_STRING(0xAD);
            CI_STRING(0xAE); CI_STRING(0xAF); CI_STRING(0x6C); CI_STRING(0x6D);
            CI_STRING(0x6E); CI_STRING(0x6F); default: return nullptr;
        }
#undef CI_STRING
    }
}
