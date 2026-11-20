
template<variants V>
void core<V>::materialize_deferred_fetch(decoded_cell &cell) {
    materialize_deferred_fetch(*active_cached_block, cell);
}

template<variants V>
void core<V>::materialize_deferred_fetch(decoded_block &block, decoded_cell &cell) {
    assert(&cell == &block.cells[block.instruction_count - 1]);
    const host_work_scope work(*this);
    executing_cell = &cell;
    const bool cs32 = traits::isa386 && segd[SEG_CS].db;
    const u32 eip = cs32 ? regs.EIP : regs.IP;
    span_chk(SEG_CS, eip, 1);
    const u32 linear = segd[SEG_CS].base + eip;
    const u32 physical = translate_fetch(linear);
    decoded_cell_build build{};
    std::array<u32, 15> physical_bytes{};
    std::array<u8, 15> code_bytes{};
    if (!decode_cached_instruction(eip, build, linear & ~0xFFFu, physical & ~0xFFFu,
                                   physical_bytes, code_bytes, false)) {
        fprintf(stderr, "[x86] fatal: deferred CI fetch failed at %04x:%08x\n", regs.CS, eip);
        abort();
    }
    block.native = nullptr;
    block.native_live = false;
    block.native_family = nullptr;
    build.prefix_cycles |= cell.prefix_cycles & decoded_cell_shadow_successor;
    build.pc_offset = cell.pc_offset;
    note_native_hypercall(linear, build);
    build.exec = resolve_cell_exec(build);
    for (u32 byte = 0; byte < build.length; ++byte) {
        const u32 page = physical_bytes[byte] >> 12;
        code_page_spans[page] |= 1ull << ((physical_bytes[byte] & 0xFFFu) >> 6);
        mark_code_byte(physical_bytes[byte]);
        const u32 index = ((block.start_linear & 0xFFFu) + block.byte_span) >> 12;
        if (index == block.page_count) {
            assert(block.page_count < cached_decode_source_limit);
            mark_code_page(page);
            block.append_source_page(page, code_page_version[page]);
        }
        ++block.byte_span;
    }
    block.code_hash = code_hashing::append(block.code_hash, code_bytes.data(), build.length);
    cell = static_cast<const decoded_cell &>(build);
    block.ci_required_mask |= build.ci_required_mask;
    block.cells.pop_back();
    if (!compile_cached_block(block, block.start_linear - segd[SEG_CS].base,
                              block.start_linear & ~0xFFFu,
                              block.physical_start & ~0xFFFu, &build)) {
        fprintf(stderr, "[x86] fatal: deferred CI suffix completion failed at %04x:%08x\n",
                regs.CS, eip);
        abort();
    }
    refresh_ci_dispatch_entries(block);
    if ((native_state_mask & block.ci_required_mask) != 0)
        cached_chain_force_checked = true;
    set_ci_checked_policy(block, cached_chain_force_checked);
    block.native_attach_attempted = false;
    if (native_state) native_attach(block);
    native_publish_dispatch(block);
    executing_cell = nullptr;
}

template<variants V>
X86_PRESERVE_NONE void core<V>::cached_deferred_fetch(core *cpu, decoded_cell *cell) {
    assert(cpu->cached_chain_active);
    cpu->regs.EIP = cpu->decoded_cell_eip(*cell);
    cpu->clear_access_cpl();
    cpu->clear_cached_instruction_transients();
    cpu->d.start_IP = cpu->regs.EIP;
    cpu->d.cyc = 0;
    cpu->d.fetched = 0;
    cpu->d.rep = 0;
    cpu->start_regs = cpu->regs;
    cpu->restart_eip_only = false;
    cpu->materialize_deferred_fetch(*cell);
    [[clang::musttail]] return X86_CI_CELL_TARGET(cpu, cell)(cpu, cell);
}

template<variants V>
template<bool Resume>
X86_PRESERVE_NONE void core<V>::cached_sensitive_entry(core *cpu, decoded_cell *cell) {
    auto &block = *cpu->active_cached_block;
    cpu->set_limited_cs_policy(block, false);
    if constexpr (!Resume) {
        assert(cell == block.cells.data());
        cpu->cached_block_start_eip = cpu->regs.EIP;
        cpu->cached_cell_index = cpu->cached_cell_offset = 0;
        cpu->note_cached_block_entry(block);
        cpu->cached_chain_host_mmu = !block.no_host_mmu &&
            (cpu->regs.CR0 & 0x80000000u) && !cpu->access_cpl_active() && cpu->host_mmu_cpl_admitted();
        if (block.region_data())
            cpu->cached_region_checkpoint_cycles = *cpu->cached_chain_master_cycles;
    } else {
        assert(cell == block.cells.data() + cpu->cached_cell_index);
    }
    instruction_context context{};
    if (!cpu->begin_instruction(false, context)) {
        *cpu->cached_chain_master_cycles += cpu->instruction_ticks(cpu->d.cyc);
        return;
    }
    context.clear_rf_after |= cpu->regs.F.RF;
    if constexpr (Resume)
        context.entered_with_shadow |=
            (cell->prefix_cycles & decoded_cell_shadow_successor) != 0;
    cpu->load_cached_cell(*cell);
#if defined(PC_MEMORY_TIMING)
    cpu->memory_timing_fetch(cpu->phys(SEG_CS, cpu->decoded_cell_eip(*cell)), cell->length);
#endif
    cpu->execute_decoded_cell_once(*cell);
    const bool traps_after = cpu->d.trap_pending && !cpu->guest_reset_pending;
    const u32 consumed = cpu->finish_instruction(context, cell);
    if (traps_after) cpu->virtual_end() = true;
    if (context.entered_with_shadow && !cpu->interrupt_inhibit &&
        cpu->pin_INTR && cpu->regs.F.IF) {
        cpu->virtual_end() = true;
        cpu->request_pending_interrupt_boundary();
    }
    if (cpu->native_code_write_ci_resume_exit_after_retry) {
        cpu->native_code_write_ci_resume_exit_after_retry = false;
        cpu->virtual_end() = true;
    }
    if (cpu->virtual_end()) {
        if constexpr (Resume) {
            *cpu->cached_chain_master_cycles +=
                cpu->settle_virtual_block_escape(consumed, true);
        } else {
            *cpu->cached_chain_master_cycles += consumed;
            if constexpr (!traits::timing_p5 && !traits::timing_p6)
                cpu->cycles += consumed;
        }
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        ++cpu->cached_chain_retired;
#endif
        cpu->executing_cell = nullptr;
        return;
    }
    if (cpu->d.rep && cpu->d.string_op && consumed > cell->modeled_cycles) {
        *cpu->cached_chain_master_cycles += consumed - cell->modeled_cycles;
        if constexpr (!traits::timing_p5 && !traits::timing_p6)
            cpu->cycles += consumed - cell->modeled_cycles;
    }
    cpu->cached_chain_host_mmu = !block.no_host_mmu &&
        (cpu->regs.CR0 & 0x80000000u) && !cpu->access_cpl_active() && cpu->host_mmu_cpl_admitted();
    cpu->cached_chain_force_checked = block.no_host_mmu ||
        (cpu->native_state_mask & block.ci_required_mask) != 0;
    cpu->set_ci_checked_policy(block, cpu->cached_chain_force_checked);
    cpu->executing_cell = nullptr;
    decoded_cell *next = cell + 1;
    [[clang::musttail]] return X86_CI_CELL_TARGET(cpu, next)(cpu, next);
}

template<variants V>
X86_PRESERVE_NONE void core<V>::cached_native_ci_entry(core *cpu, decoded_cell *cell) {
    cpu->set_limited_cs_policy(*cpu->active_cached_block, false);
    if (cpu->regs.F.TF || cpu->regs.F.RF || cpu->interrupt_inhibit || cpu->rf_pending_clear)
        [[clang::musttail]] return cached_sensitive_entry<true>(cpu, cell);
    [[clang::musttail]] return X86_CI_CELL_TARGET(cpu, cell)(cpu, cell);
}

template<variants V>
__attribute__((noinline)) void core<V>::run_cached_ci(decoded_block &block,
                                                       u32 first_index, bool fresh_entry,
                                                       bool sensitive) {
#if defined(PC_CI_RUNTIME_PROFILES)
    note_ctrans_ci_block();
#endif
    if (fresh_entry && block.region_data())
        cached_region_checkpoint_cycles = *cached_chain_master_cycles;
    assert(block.instruction_slot(first_index));
    set_limited_cs_policy(block, false);
    decoded_cell *first = block.cells.data() + first_index;
    if (!sensitive) {
        cached_chain_force_checked = cached_chain_force_checked || block.no_host_mmu ||
            (native_state_mask & block.ci_required_mask) != 0;
        set_ci_checked_policy(block, cached_chain_force_checked);
    }
    if (!fresh_entry && native_code_write_ci_resume_exit_after_retry &&
        !install_ci_source_store_successor(first)) std::abort();
    if (sensitive) {
        if (fresh_entry) cached_sensitive_entry<false>(this, first);
        else cached_sensitive_entry<true>(this, first);
    }
    else X86_CI_CELL_TARGET(this, first)(this, first);
}

#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
template<variants V>
__attribute__((noinline)) void core<V>::run_cached_tier(ci_dispatch_entry &entry) {
    entry.exec(this, reinterpret_cast<decoded_cell *>(&entry));
}
#endif

template<variants V>
bool core<V>::run_cached_chain(decoded_block &block, u64 *master_cycles,
                                                    const i64 *next_event,
                                                    u64 fallback_deadline) {
    const bool code_write_resume = native_code_write_ci_resume_pending;
    const bool memory_reflect_resume = native_memory_reflect_ci_resume_pending;
    const bool fault_resume = code_write_resume || memory_reflect_resume;
    decoded_block *const resume_owner =
        fault_resume ? static_cast<decoded_block *>(native_burst_ci) : nullptr;
    const u32 resume_index = fault_resume ? native_burst_ci_cell : UINT32_MAX;
    cached_chain_master_cycles = master_cycles;
    begin_ci_clock(master_cycles);
    cached_chain_next_event = next_event;
    cached_chain_fallback_deadline = fallback_deadline;
    if (!fault_resume) {
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        cached_chain_retired = 0;
        cached_chain_settled_cells = 0;
#endif
        cached_chain_settled_cycles = 0;
        native_burst_ci_cell = UINT32_MAX;
    }
    native_dispatch_validation_owner = nullptr;
    cached_chain_guard_miss = false;
    cached_chain_force_checked = memory_reflect_resume && block.no_host_mmu;
    cached_chain_active = true;
    cached_chain_host_mmu =
        !block.no_host_mmu && (regs.CR0 & 0x80000000u) &&
        !access_cpl_active() && host_mmu_cpl_admitted();
    if (fault_resume) [[unlikely]] {
        u32 first_index = 0;
        bool valid = resume_owner == &block && block.instruction_slot(resume_index) &&
                     cached_cell_index == resume_index;
        u32 byte_offset = 0;
        u32 static_prefix = 0;
        u32 retired_prefix = resume_index;
        if (valid) {
            if (const auto *region = block.region_data()) {
                const auto &site = region->sites[resume_index];
                byte_offset = segd[SEG_CS].base + site.eip - block.start_linear;
                static_prefix = site.local_cycles;
                retired_prefix = site.local_retired;
            } else {
                for (u32 n = 0; n < resume_index; n++) {
                    byte_offset += block.cells[n].length;
                    static_prefix += block.cells[n].modeled_cycles;
                }
            }
            valid = cached_cell_offset == byte_offset &&
                    block.start_linear + byte_offset == segd[SEG_CS].base + regs.EIP &&
                    cached_chain_settled_cycles == static_prefix;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            valid = valid && cached_chain_settled_cells == retired_prefix;
#endif
        }
        native_code_write_ci_resume_pending = false;
        native_memory_reflect_ci_resume_pending = false;
        native_burst_ci = nullptr;
        native_burst_ci_cell = UINT32_MAX;
        native_bail_once = false;
        if (!valid) {
            if (memory_reflect_resume) native_memory_reflect_ci_resume_rejected++;
            else native_code_write_ci_resume_bad_contract++;
            native_code_write_ci_resume_exit_after_retry = false;
            cached_chain_active = false;
            cached_chain_host_mmu = false;
            cached_chain_force_checked = false;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            cached_chain_settled_cells = 0;
#endif
            cached_chain_settled_cycles = 0;
            end_ci_clock();
            cached_chain_master_cycles = nullptr;
            cached_chain_next_event = nullptr;
            virtual_end() = true;
            return false;
        }
        first_index = resume_index;
        cached_chain_settled_cycles = 0;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        cached_chain_retired += retired_prefix;
#endif
        if (memory_reflect_resume) native_memory_reflect_ci_resume_consumed++;
        else native_code_write_ci_resume_consumed++;
        void *copied = nullptr;
        if ((memory_reflect_resume || code_write_resume) && !regs.F.RF && !rf_pending_clear) {
            const u32 cell_eip = regs.EIP;
            regs.EIP = cached_block_start_eip;
            copied = native_copied_continuation(block, first_index, code_write_resume);
            if (!copied) regs.EIP = cell_eip;
            else native_code_write_ci_resume_exit_after_retry = false;
        }
        if (copied) {
            if constexpr (hot_slow)
                if (auto *target = native_resume_chain(&block, copied)) {
                    const u32 index = native_burst_ci_cell;
                    native_burst_ci_cell = UINT32_MAX;
                    run_cached_ci(*target, index == UINT32_MAX ? 0 : index, index == UINT32_MAX);
                }
        } else {
            run_cached_ci(block, first_index, false, regs.F.RF || rf_pending_clear);
        }
    } else if (regs.F.TF || regs.F.RF || interrupt_inhibit || rf_pending_clear) {
        run_cached_ci(block, 0, true, true);
    } else {
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
        ci_dispatch_entry &entry = block.native_live ? block.jit_dispatch : block.ci_dispatch;
        run_cached_tier(entry);
#else
        run_cached_ci(block, 0, true);
#endif
    }
    restore_ci_source_store_successor();
    end_ci_clock();
    cached_chain_active = false;
    cached_chain_host_mmu = false;
    cached_chain_force_checked = false;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
    cached_chain_settled_cells = 0;
#endif
    cached_chain_settled_cycles = 0;
    native_burst_ci_cell = UINT32_MAX;
    native_code_write_ci_resume_exit_after_retry = false;
    native_dispatch_validation_owner = nullptr;
    cached_chain_master_cycles = nullptr;
    cached_chain_next_event = nullptr;
    return cached_chain_guard_miss;
}

#include "direct_scalar.inc"
#include "direct_memory.inc"
#include "direct_control.inc"
#include "direct_system.inc"
#include "direct_segment.inc"
#include "direct_far.inc"
#include "direct_string.inc"
#include "direct_x87.inc"
#include "direct_simd.inc"

template<variants V>
template<u8 Opcode, bool Osize32>
X86_PRESERVE_NONE void core<V>::cached_register_transfer(core *cpu, decoded_cell *cell) {
    static_assert((Opcode >= 0x88 && Opcode <= 0x8B) ||
                  (Opcode >= 0x90 && Opcode <= 0x97) ||
                  (Opcode >= 0xB0 && Opcode <= 0xBF));
    assert(!cpu->native_code_write_ci_resume_exit_after_retry);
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
    const u32 instruction_eip = cpu->ci_watch_active ? cpu->decoded_cell_eip(*cell) : 0;
#endif
    if constexpr (Opcode >= 0xB0) {
        // the AH..BH aliases
        if constexpr (!(Opcode & 8)) ci_scalar_reg<u8>(cpu->regs, Opcode & 7, cell->immediate0);
        else if constexpr (Osize32) ci_scalar_reg<u32>(cpu->regs, Opcode & 7, cell->immediate0);
        else ci_scalar_reg<u16>(cpu->regs, Opcode & 7, cell->immediate0);
    } else if constexpr (Opcode >= 0x90) {
        if constexpr (Opcode != 0x90) {
            if constexpr (Osize32) {
                const u32 before = cpu->regs.EAX;
                cpu->regs.EAX = ci_scalar_reg<u32>(cpu->regs, Opcode & 7);
                ci_scalar_reg<u32>(cpu->regs, Opcode & 7, before);
            } else {
                const u16 before = cpu->regs.AX;
                cpu->regs.AX = ci_scalar_reg<u16>(cpu->regs, Opcode & 7);
                ci_scalar_reg<u16>(cpu->regs, Opcode & 7, before);
            }
        }
    } else {
        [[clang::always_inline]] execute_cached_mov<Opcode, Osize32, true>(cpu, *cell);
    }
#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_MEMORY_TIMING)
    cpu->note_ci_profile_retire(Opcode, cell->opcode2);
#endif

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (cpu->ci_watch_active) [[unlikely]]
        cpu->ci_value_watch(cell, instruction_eip);
#endif
    decoded_cell *next = cell + 1;
    [[clang::musttail]] return X86_CI_CELL_TARGET(cpu, next)(cpu, next);
}

template<variants V>
template<typename core<V>::insfunc Handler, bool Snapshot, bool MinimalCell, bool PrepareEA,
         typename core<V>::insfunc ColdHandler, bool AssumeHostMmu, bool Single,
         bool ShadowSuccessor, bool ForceChecked>
X86_PRESERVE_NONE void core<V>::cached_dispatch(core *cpu, decoded_cell *cell) {
    constexpr bool requests_interrupt_boundary =
        Handler == &core::ins_popf || ColdHandler == &core::ins_popf ||
        Handler == &core::template ins_popf_impl<false> ||
        Handler == &core::template ins_popf_impl<true> ||
        ColdHandler == &core::template ins_popf_impl<false> ||
        ColdHandler == &core::template ins_popf_impl<true> ||
        Handler == &core::ins_iret || ColdHandler == &core::ins_iret ||
        Handler == &core::template ins_cached_generic<&core::ins_popf> ||
        Handler == &core::template ins_cached_generic<&core::ins_iret>;
    if constexpr (Single) {
        if constexpr (traits::isa586 || !Snapshot) {
            cpu->start_regs.CS = cpu->regs.CS;
            cpu->start_regs.EIP = cpu->d.start_IP;
            cpu->restart_eip_only = true;
        }
        if constexpr (PrepareEA) cpu->calculate_decoded_ea(cell->ea);
        if constexpr (ForceChecked) {
            const bool raw = cpu->cached_chain_host_mmu;
            cpu->cached_chain_host_mmu = false;
            [[clang::always_inline]] ColdHandler(cpu);
            cpu->cached_chain_host_mmu = raw;
        } else {
            [[clang::always_inline]] ColdHandler(cpu);
        }
        if constexpr (requests_interrupt_boundary)
            cpu->request_pending_interrupt_boundary();
        return;
    }

#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->begin_instruction();
#endif

    assert(!cpu->rf_pending_clear);
    cpu->regs.EIP = cpu->decoded_cell_eip(*cell);
    cpu->clear_access_cpl();
    cpu->clear_cached_instruction_transients();
    cpu->d.start_IP = cpu->regs.EIP;
    if constexpr (traits::isa586 || !Snapshot) {
        cpu->start_regs.CS = cpu->regs.CS;
        cpu->start_regs.EIP = cpu->regs.EIP;
        cpu->restart_eip_only = true;
    } else {
        cpu->start_regs = cpu->regs;
        cpu->restart_eip_only = false;
    }

    if constexpr (MinimalCell && (traits::timing_p5 || traits::timing_p6)) {
        cpu->executing_cell = cell;
        cpu->immediate_index = 0;
        cpu->d.asize32 = cell->asize32;
        cpu->d.fetched = cell->length;
        cpu->d.cyc = decoded_prefix_cycles(*cell);
        cpu->advance_decoded_eip(cell->length);
    } else {
        cpu->load_cached_cell(*cell);
    }
    if constexpr (ShadowSuccessor)
        cpu->interrupt_inhibit = false;
#if defined(PC_AUDIO_STATE_PROFILE) && PC_AUDIO_STATE_PROFILE && defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    const auto &boundary = cpu->execution_options.boundary_diagnostics;
    if (boundary.deadline_eip && cpu->cached_chain_master_cycles &&
        cpu->regs.EIP - *boundary.deadline_eip <= 20) {
        const u64 master = *cpu->cached_chain_master_cycles;
        if (!boundary.trace || boundary.trace->contains(master))
            fprintf(stderr, "[BLOCK-NE] ci eip=%08x m=%llu ne=%lld\n", cpu->regs.EIP,
                    static_cast<unsigned long long>(master),
                    cpu->cached_chain_next_event
                        ? static_cast<long long>(*cpu->cached_chain_next_event) : -1);
    }
#endif
    if constexpr (PrepareEA) cpu->calculate_decoded_ea(cell->ea);
#if defined(X86_SLOW_PROFILE)
    cpu->note_slow_ci(cell);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    cpu->note_ctrans_ci_cell(cell->opcode);
#endif
#if defined(PC_CI_RAW_ONLY)
    if constexpr (ForceChecked) {
        const bool raw = cpu->cached_chain_host_mmu;
        cpu->cached_chain_host_mmu = false;
        [[clang::always_inline]] Handler(cpu);
        cpu->cached_chain_host_mmu = raw;
    } else if constexpr (AssumeHostMmu) {
        __builtin_assume(cpu->cached_chain_host_mmu);
        [[clang::always_inline]] Handler(cpu);
    } else
#endif
    {
        [[clang::always_inline]] Handler(cpu);
    }
    if (decoded_cell_starts_interrupt_shadow(*cell) && cell->opcode != 0xFB &&
        cpu->active_cached_block &&
        (cpu->native_state_mask & cpu->active_cached_block->ci_required_mask) != 0) {
        cpu->cached_chain_force_checked = true;
        cpu->set_ci_checked_policy(*cpu->active_cached_block, true);
    }
    if constexpr (requests_interrupt_boundary)
        cpu->request_pending_interrupt_boundary();

    u32 consumed;
    if (cpu->cached_post_instruction_fault_possible()) [[unlikely]] {
        consumed = cpu->finish_cached_instruction(false, cell);
    } else {
        if constexpr (traits::timing_p5 || traits::timing_p6) {
            const bool dynamic_rep = cpu->d.rep && cpu->d.string_op;
            if (!dynamic_rep)
                cpu->d.cyc = cell->modeled_cycles;
        }
#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_MEMORY_TIMING)
        cpu->note_ci_profile_retire(cell->opcode, cell->opcode2);
#endif

        cpu->clear_access_cpl();
        if constexpr (!traits::timing_p5 && !traits::timing_p6)
            cpu->cycles += cpu->instruction_ticks(cpu->d.cyc);
        if constexpr (traits::timing_p5 || traits::timing_p6)
            consumed = cpu->d.rep && cpu->d.string_op ? cpu->instruction_ticks(cpu->d.cyc) : cpu->d.cyc;
        else consumed = cpu->instruction_ticks(cpu->d.cyc);
        cpu->virtual_end() = cpu->virtual_end() || cpu->d.rep_budget_end;
    }

    // Recognize a pending maskable interrupt immediately after the one protected instruction.
    if constexpr (ShadowSuccessor) {
        if (!decoded_cell_starts_interrupt_shadow(*cell) &&
            cpu->pin_INTR && cpu->regs.F.IF) [[unlikely]] {
            cpu->virtual_end() = true;
            cpu->request_pending_interrupt_boundary();
        }
    }

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (cpu->ci_watch_active) [[unlikely]]
        cpu->ci_value_watch(cell, cpu->d.start_IP, consumed);
#endif

    if (cpu->native_code_write_ci_resume_exit_after_retry) [[unlikely]] {
        cpu->native_code_write_ci_resume_exit_after_retry = false;
        cpu->virtual_end() = true;
    }

    if constexpr (traits::timing_p5 || traits::timing_p6) {
        if (cpu->virtual_end()) {
            *cpu->cached_chain_master_cycles +=
                cpu->settle_virtual_block_escape(consumed, true);
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            const u32 slot = static_cast<u32>(cell - cpu->active_cached_block->cells.data());
            const auto *region = cpu->active_cached_block->region_data();
            const u32 owner_retired = region ? region->sites[slot].local_retired + 1 : slot + 1;
            assert(owner_retired >= cpu->cached_chain_settled_cells);
            cpu->cached_chain_retired += owner_retired - cpu->cached_chain_settled_cells;
            cpu->cached_chain_settled_cells = 0;
#endif
            cpu->cached_chain_settled_cycles = 0;
            cpu->executing_cell = nullptr;
            return;
        }
        if (cpu->d.rep && cpu->d.string_op && consumed > cell->modeled_cycles) {
            *cpu->cached_chain_master_cycles += consumed - cell->modeled_cycles;
        }
    } else {
        *cpu->cached_chain_master_cycles += consumed ? consumed : 1;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        cpu->cached_chain_retired++;
#endif
        if (cpu->virtual_end()) {
            cpu->executing_cell = nullptr;
            return;
        }
    }

    cpu->executing_cell = nullptr;
    decoded_cell *next = cell + 1;
    [[clang::musttail]] return X86_CI_CELL_TARGET(cpu, next)(cpu, next);
}

template<variants V>
template<typename core<V>::insfunc Handler>
void core<V>::ins_cached_generic(core *cpu) {
    if (cpu->d.has_lock && traits::isa386 && cpu->d.opcode != 0x0F && !cpu->takes_modrm[cpu->d.opcode])
        cpu->fault(6);
    [[clang::always_inline]] Handler(cpu);
}

#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
#if defined(X86_SLOW_PROFILE)
template<variants V>
void core<V>::note_slow_ci(const decoded_cell *cell) {
    if (!slow_ci_pending) return;
    slow_ci_pending = false;
    if (!slow_counts || !active_cached_block || !cell) return;
    const auto &block = *active_cached_block;
    const auto family = slow_profile::family(block.cells.data(), block.instruction_count);
    slow_counts[(cell == block.cells.data() ? slow_profile::ci : slow_profile::resume)
                + family]++;
}
#endif
template<variants V>
X86_PRESERVE_NONE void core<V>::cached_block_resolve_entry(
    core *cpu, decoded_cell *) {
    if (cpu->dynamic_break_pending || (cpu->dynamic_poll_target && cpu->dynamic_poll_due()))
        [[unlikely]] {
        cpu->virtual_end() = true;
        return;
    }
#if defined(X86_SLOW_PROFILE)
    if (cpu->slow_counts) cpu->slow_counts[slow_profile::resolver]++;
#endif
    decoded_block *target = nullptr;
#if defined(EMUSYNE_X64_PARA) && defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    const bool compile_requested = cpu->native_dispatch_validation_owner != nullptr ||
                                   cpu->native_burst_exit_reason == 4;
    cpu->native_dispatch_validation_owner = nullptr;
    cpu->native_burst_exit_reason = 0;
    if (!compile_requested)
#endif
        target = cpu->link_cached_block();
    if (!target || target->cells.empty()) {
        cpu->clear_access_cpl();
        cpu->clear_cached_instruction_transients();
        cpu->d.cyc = cpu->d.fetched = cpu->d.rep = 0;
        cpu->d.fetch_phys_valid = false;
        cpu->d.start_IP = cpu->regs.EIP;
        cpu->start_regs.CS = cpu->regs.CS;
        cpu->start_regs.EIP = cpu->regs.EIP;
        cpu->restart_eip_only = true;
        cpu->executing_cell = nullptr;
        const u32 offset = traits::isa386 && cpu->segd[SEG_CS].db
            ? cpu->regs.EIP : cpu->regs.IP;
        cpu->span_chk(SEG_CS, offset, 1);
        (void)cpu->xlate(cpu->phys(SEG_CS, offset), false);
        cpu->begin_cached_block();
#if defined(EMUSYNE_X64_PARA) && defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        const bool reused_owner = cpu->active_cached_block && !cpu->pending_decode_block;
#endif
        cpu->compile_pending_cached_block();
        target = cpu->active_cached_block;
        if (!target || target->cells.empty()) {
            fprintf(stderr, "[x86] fatal: aperture resolver failed to compile %04x:%08x\n",
                    cpu->regs.CS, cpu->regs.EIP);
            abort();
        }
#if defined(EMUSYNE_X64_PARA) && defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        if (reused_owner) cpu->native_publish_dispatch(*target);
#endif
    }
    if (cpu->regs.F.TF || cpu->regs.F.RF || cpu->interrupt_inhibit || cpu->rf_pending_clear) {
        cpu->active_cached_block = target;
#if defined(PC_CI_RUNTIME_PROFILES)
        cpu->note_ctrans_ci_block();
#endif
        [[clang::musttail]] return cached_sensitive_entry(cpu, target->cells.data());
    }
    ci_dispatch_entry *entry = target->native_live
        ? &target->jit_dispatch
        : &target->ci_dispatch;
    [[clang::musttail]] return entry->exec(
        cpu, reinterpret_cast<decoded_cell *>(entry));
}

template<variants V>
template<bool PreferNative, bool CheckCiGuard, bool Region, bool Checked, bool LimitedCs>
X86_PRESERVE_NONE void core<V>::cached_block_tier_entry(
    core *cpu, decoded_cell *opaque) {
    auto *entry = reinterpret_cast<ci_dispatch_entry *>(opaque);
    decoded_block *target = entry->owner;
    const u32 linear = cpu->segd[SEG_CS].base + cpu->regs.EIP;
    if (!target || !target->valid || target->cells.empty() ||
        target->start_linear != linear || target->mode != cpu->cached_block_mode() ||
        (!cpu->physical_block_cache_enabled &&
         target->mapping_epoch != cpu->mapping_epoch)) {
        [[clang::musttail]] return cached_block_resolve_entry(cpu, opaque);
    }


    cpu->active_cached_block = target;
    cpu->cached_block_start_eip = cpu->regs.EIP;
    cpu->cached_cell_index = 0;
    cpu->cached_cell_offset = 0;
    const bool was_live = target->native_live;
    const bool fetch_a_was_missing = cpu->note_cached_block_entry(*target);
    if (fetch_a_was_missing) cpu->native_publish_dispatch(*target);
    if constexpr (!PreferNative) {
        if (!was_live && target->native_live) [[unlikely]]
            [[clang::musttail]] return target->jit_dispatch.exec(
                cpu, reinterpret_cast<decoded_cell *>(&target->jit_dispatch));
    }
    cpu->cached_chain_host_mmu =
        !target->no_host_mmu &&
        (cpu->regs.CR0 & 0x80000000u) && !cpu->access_cpl_active() && cpu->host_mmu_cpl_admitted();
#if defined(PC_CI_RAW_ONLY)
    cpu->cached_chain_force_checked = target->no_host_mmu;
#else
    cpu->cached_chain_force_checked = false;
#endif

    u32 first_index = 0;
    bool indexed_resume = false;
    if constexpr (PreferNative) {
        target = cpu->native_chain(target);
        if (!target) {
            if (cpu->native_bail_once) {
                fprintf(stderr, "[x86] fatal: native side exit lost its CI owner\n");
                abort();
            }
            if (cpu->native_burst_exit_reason == 4 && !cpu->guest_reset_pending)
                [[clang::musttail]] return cached_block_resolve_entry(cpu, opaque);
            return;
        }
        if (cpu->native_burst_ci_cell != UINT32_MAX) {
            first_index = cpu->native_burst_ci_cell;
            cpu->native_burst_ci_cell = UINT32_MAX;
            indexed_resume = true;
        }
    }

    if constexpr (PreferNative) {
    } else if constexpr (Checked) {
        if (!indexed_resume) {
            cpu->cached_chain_force_checked = target->no_host_mmu ||
                (cpu->native_state_mask & target->ci_required_mask) != 0;
            cpu->set_ci_checked_policy(*target, cpu->cached_chain_force_checked);
        }
    } else if constexpr (CheckCiGuard) {
        if (!indexed_resume && (cpu->native_state_mask & target->ci_required_mask) != 0) {
#if defined(PC_CI_RAW_ONLY)
            const bool ci_checked_memory = target->no_host_mmu;
#else
            constexpr bool ci_checked_memory = false;
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
            if (cpu->count_ctrans) [[unlikely]] {
                if (ci_checked_memory) cpu->ctrans_chain_guard_no_host_mmu++;
                if ((cpu->native_state_mask & target->ci_required_mask) != 0)
                    cpu->ctrans_chain_guard_required_mask++;
            }
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
            if (cpu->ci_profile) [[unlikely]] {
                if (ci_checked_memory) cpu->ci_profile->chain_guard_no_host_mmu++;
                if ((cpu->native_state_mask & target->ci_required_mask) != 0)
                    cpu->ci_profile->chain_guard_required_mask++;
            }
#endif

            cpu->cached_chain_force_checked = true;
            cpu->set_ci_checked_policy(*target, true);
        }
    }
    if constexpr (PreferNative) {
        if (!indexed_resume && target->region_data())
            cpu->cached_region_checkpoint_cycles = *cpu->cached_chain_master_cycles;
    } else if constexpr (Region) {
        cpu->cached_region_checkpoint_cycles = *cpu->cached_chain_master_cycles;
    }
    if constexpr (LimitedCs) {
        const bool interior = cpu->limited_cs_interior_proven(*target);
        if (target->extra_sources->limited_cs_bound != interior)
            cpu->set_limited_cs_policy(*target, interior);
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    cpu->note_ctrans_ci_block();
#endif
    decoded_cell *first = target->cells.data() + first_index;
    if constexpr (PreferNative)
        [[clang::musttail]] return cached_native_ci_entry(cpu, first);
    [[clang::musttail]] return X86_CI_CELL_TARGET(cpu, first)(cpu, first);
}

#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
template<variants V>
template<bool PreferNative>
X86_PRESERVE_NONE void core<V>::cached_block_fetch_prefix_entry(
    core *cpu, decoded_cell *prefix_cell) {
    auto *target = static_cast<decoded_block *>(__atomic_load_n(
        reinterpret_cast<void **>(reinterpret_cast<u8 *>(prefix_cell) - 16),
        __ATOMIC_ACQUIRE));
    auto *entry = PreferNative ? &target->jit_dispatch : &target->ci_dispatch;
    [[clang::musttail]] return entry->exec(cpu, reinterpret_cast<decoded_cell *>(entry));
}

template<variants V>
template<bool PreferNative, bool CheckCiGuard, bool Region, bool Checked,
         bool TrackNative, bool LimitedCs>
X86_PRESERVE_NONE void core<V>::cached_block_prefix_entry(
    core *cpu, decoded_cell *prefix_cell) {
    auto **opaque_slot = reinterpret_cast<void **>(
        reinterpret_cast<u8 *>(prefix_cell) - 16);
    auto *target = static_cast<decoded_block *>(
        __atomic_load_n(opaque_slot, __ATOMIC_ACQUIRE));
    if constexpr (PreferNative || LimitedCs) {
        const u32 ip = LimitedCs && !cpu->segd[SEG_CS].db ? cpu->regs.IP : cpu->regs.EIP;
        const u32 linear = cpu->segd[SEG_CS].base + ip;
        if (!target || !target->valid || target->cells.empty() ||
            target->start_linear != linear || target->mode != cpu->cached_block_mode() ||
            (!cpu->physical_block_cache_enabled &&
             target->mapping_epoch != cpu->mapping_epoch)) {
            [[clang::musttail]] return cached_block_resolve_entry(cpu, prefix_cell);
        }
    }


    cpu->active_cached_block = target;
    cpu->cached_block_start_eip = cpu->regs.EIP;
    cpu->cached_cell_index = 0;
    cpu->cached_cell_offset = 0;
    if constexpr (PreferNative) {
        const bool fetch_a_was_missing = cpu->note_cached_block_entry(*target);
        if (fetch_a_was_missing) cpu->native_publish_dispatch(*target);
        cpu->cached_chain_host_mmu =
            !target->no_host_mmu &&
            (cpu->regs.CR0 & 0x80000000u) && !cpu->access_cpl_active() && cpu->host_mmu_cpl_admitted();
#if defined(PC_CI_RAW_ONLY)
        cpu->cached_chain_force_checked = target->no_host_mmu;
#else
        cpu->cached_chain_force_checked = false;
#endif
    } else {
#if defined(PC_CI_RUNTIME_PROFILES)
        cpu->note_cached_entry_profile(*target);
#endif
        if constexpr (TrackNative) {
            const bool was_live = target->native_live;
            cpu->native_note_entry(*target);
            if (!was_live && target->native_live) [[unlikely]]
                [[clang::musttail]] return target->jit_dispatch.exec(
                    cpu, reinterpret_cast<decoded_cell *>(&target->jit_dispatch));
        }
        cpu->cached_chain_host_mmu = true;
        cpu->cached_chain_force_checked = false;
    }

    u32 first_index = 0;
    bool indexed_resume = false;
    if constexpr (PreferNative) {
        target = cpu->native_chain(target);
        if (!target) {
            if (cpu->native_bail_once) {
                fprintf(stderr, "[x86] fatal: native side exit lost its CI owner\n");
                abort();
            }
            if (cpu->native_burst_exit_reason == 4 && !cpu->guest_reset_pending)
                [[clang::musttail]] return cached_block_resolve_entry(cpu, prefix_cell);
            return;
        }
        if (cpu->native_burst_ci_cell != UINT32_MAX) {
            first_index = cpu->native_burst_ci_cell;
            cpu->native_burst_ci_cell = UINT32_MAX;
            indexed_resume = true;
        }
    }

    if constexpr (PreferNative) {
    } else if constexpr (Checked) {
        if (!indexed_resume) {
            cpu->cached_chain_force_checked = target->no_host_mmu ||
                (cpu->native_state_mask & target->ci_required_mask) != 0;
            cpu->set_ci_checked_policy(*target, cpu->cached_chain_force_checked);
        }
    } else if constexpr (CheckCiGuard) {
        if (!indexed_resume && (cpu->native_state_mask & target->ci_required_mask) != 0) {
#if defined(PC_CI_RAW_ONLY)
            const bool ci_checked_memory = target->no_host_mmu;
#else
            constexpr bool ci_checked_memory = false;
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
            if (cpu->count_ctrans) [[unlikely]] {
                if (ci_checked_memory) cpu->ctrans_chain_guard_no_host_mmu++;
                if ((cpu->native_state_mask & target->ci_required_mask) != 0)
                    cpu->ctrans_chain_guard_required_mask++;
            }
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
            if (cpu->ci_profile) [[unlikely]] {
                if (ci_checked_memory) cpu->ci_profile->chain_guard_no_host_mmu++;
                if ((cpu->native_state_mask & target->ci_required_mask) != 0)
                    cpu->ci_profile->chain_guard_required_mask++;
            }
#endif

            cpu->cached_chain_force_checked = true;
            cpu->set_ci_checked_policy(*target, true);
        }
    }
    if constexpr (PreferNative) {
        if (!indexed_resume && target->region_data())
            cpu->cached_region_checkpoint_cycles = *cpu->cached_chain_master_cycles;
    } else if constexpr (Region) {
        cpu->cached_region_checkpoint_cycles = *cpu->cached_chain_master_cycles;
    }
    if constexpr (LimitedCs) {
        const bool interior = cpu->limited_cs_interior_proven(*target);
        if (target->extra_sources->limited_cs_bound != interior)
            cpu->set_limited_cs_policy(*target, interior);
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    cpu->note_ctrans_ci_block();
#endif
    decoded_cell *first = target->cells.data() + first_index;
    if constexpr (PreferNative)
        [[clang::musttail]] return cached_native_ci_entry(cpu, first);
    [[clang::musttail]] return X86_CI_CELL_TARGET(cpu, first)(cpu, first);
}

template<variants V>
X86_PRESERVE_NONE void core<V>::cached_block_native_prefix_entry(
    core *cpu, decoded_cell *prefix_cell) requires(hot_slow) {
    decoded_block *target = cpu->native_published_chain(prefix_cell);
    if (!target) {
        if (cpu->native_burst_exit_reason == 4 && !cpu->guest_reset_pending)
            [[clang::musttail]] return cached_block_resolve_entry(cpu, prefix_cell);
        return;
    }
    if (cpu->native_burst_ci_cell != UINT32_MAX) {
        const u32 index = cpu->native_burst_ci_cell;
        cpu->native_burst_ci_cell = UINT32_MAX;
#if defined(PC_CI_RUNTIME_PROFILES)
        cpu->note_ctrans_ci_block();
#endif
        decoded_cell *first = target->cells.data() + index;
        cpu->set_ci_checked_policy(*target, cpu->cached_chain_force_checked);
        [[clang::musttail]] return cached_native_ci_entry(cpu, first);
    }
    if (target->region_data())
        cpu->cached_region_checkpoint_cycles = *cpu->cached_chain_master_cycles;
#if defined(PC_CI_RUNTIME_PROFILES)
    cpu->note_ctrans_ci_block();
#endif
    [[clang::musttail]] return cached_native_ci_entry(cpu, target->cells.data());
}

template<variants V>
bool core<V>::cached_dispatch_validate(decoded_block &block) requires(hot_slow) {
#if defined(PC_CHURN_CENSUS)
    churn.dispatch_validate++;
#endif
    const u32 linear = segd[SEG_CS].base + regs.EIP;
    if (!block.valid || block.cells.empty() || !block.byte_span ||
        block.start_linear != linear || block.mode != cached_block_mode() ||
        (!physical_block_cache_enabled && block.mapping_epoch != mapping_epoch)) return false;
    // A live guest TLB: rereading an edited PTE is not equivalent to INVLPG.
    u32 physical;
    for (u32 n = 0; n < block.page_count; ++n) {
        const u32 page_linear = (linear & ~0xFFFu) + block.source_linear_page_offset(n);
        if (!probe_translate_fetch(page_linear, physical) || physical >> 12 != block.source_page(n))
            return false;
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    if (block_current_profile) [[unlikely]] {
        block_current_profile->calls[2]++;
        block_current_profile->hash_calls++;
        block_current_profile->hash_bytes += block.byte_span;
    }
#endif

    // Code in the board's hole: PC BIOS shadow, option ROMs.
    bool hole = false;
    for (u32 n = 0; n < block.page_count; ++n) hole |= host_mmu_hole_page(block.source_page(n));
    u64 hash = code_hashing::seed;
    if (hole) hash = cached_block_hash(block);
    else block.visit_source_spans([&](u32 offset, u32, u32 length) {
        const u32 address = linear + offset;
        if (!length) return;
        const u8 *p = host_mmu_window +
            address;
        hash = code_hashing::append(hash, p, length);
    });
    if (!block.valid || hash != block.code_hash) return false;
    bool rearm = false;
    for (u32 n = 0; n < block.page_count; ++n) {
        if (host_mmu_hole_page(block.source_page(n))) continue;
        const u32 page_linear = (linear & ~0xFFFu) + block.source_linear_page_offset(n);
        if (host_mmu_mapped_physical(page_linear) >> 12 != block.source_page(n)) return false;
        rearm |= code_page_state[block.source_page(n)] != 1;
    }
    if (rearm && !rearm_cached_block_sources(block)) return false;
    block.visit_source_spans([&](u32, u32 physical, u32 span) {
        for (u32 b = 0; b < span; ++b) mark_code_byte(physical + b);
    });
    for (u32 n = 0; n < block.page_count; ++n)
        block.source_version(n) = code_page_version[block.source_page(n)];
    block.host_dispatch_rearm = 0;
    bool published = false;
    for (auto *record = block.host_dispatch_validations.first; record; record = record->next) {
        if (record->linear != linear || record->bank != native_host_dispatch_active_bank ||
            (record->context && record->context != native_host_dispatch_context_aperture)) continue;
        record->primary_invalid = record->suffix_invalid = record->rearm = 0;
        __atomic_store_n(record->slot, record->entry, __ATOMIC_RELEASE);
        published = true;
    }
    return published;
}

template<variants V>
X86_PRESERVE_NONE void core<V>::cached_block_validate_prefix_entry(
    core *cpu, decoded_cell *prefix_cell) requires(hot_slow) {
    auto **opaque_slot = reinterpret_cast<void **>(
        reinterpret_cast<u8 *>(prefix_cell) - 16);
    auto *target = static_cast<decoded_block *>(
        __atomic_load_n(opaque_slot, __ATOMIC_ACQUIRE));
    if (!cpu->cached_dispatch_validate(*target)) {
#if defined(EMUSYNE_X64_PARA)
        cpu->native_dispatch_validation_owner = target;
#endif
        [[clang::musttail]] return cached_block_resolve_entry(cpu, prefix_cell);
    }

    ci_dispatch_entry *entry = target->native_live
        ? &target->jit_dispatch : &target->ci_dispatch;
    [[clang::musttail]] return entry->exec(
        cpu, reinterpret_cast<decoded_cell *>(entry));
}
#endif
#endif

template<variants V>
template<bool UnifiedHostDispatch, bool CheckSynchronousExit, bool PublishEip>
X86_PRESERVE_NONE void core<V>::cached_block_end(
    core *cpu, decoded_cell *terminal) {
    if constexpr (PublishEip) cpu->regs.EIP = cpu->decoded_cell_eip(*terminal);
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        *cpu->cached_chain_master_cycles += terminal->immediate0;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        assert(terminal->modeled_cycles >= cpu->cached_chain_settled_cells);
        cpu->cached_chain_retired +=
            terminal->modeled_cycles >= cpu->cached_chain_settled_cells
                ? terminal->modeled_cycles - cpu->cached_chain_settled_cells
                : 0;
#endif
    }
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
    cpu->cached_chain_settled_cells = 0;
#endif

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    const auto &boundary = cpu->execution_options.boundary_diagnostics;
    if (boundary.trace && boundary.trace->contains(*cpu->cached_chain_master_cycles)) {
        const i64 next_event = cpu->cached_chain_next_event
                                   ? *cpu->cached_chain_next_event
                                   : -1;
        const bool deadline_reached =
            next_event >= 0
                ? static_cast<i64>(*cpu->cached_chain_master_cycles) >= next_event
                : *cpu->cached_chain_master_cycles >= cpu->cached_chain_fallback_deadline;
        u32 x87_tags = 0;
        u64 x87_hash = 1469598103934665603ull;
        for (u32 n = 0; n < 8; n++)
            x87_tags |= static_cast<u32>(cpu->fpu.tag[n]) << (n * 2);
        for (u32 n = 0; n < 8; n++)
            x87_hash = (x87_hash ^ std::bit_cast<u64>(cpu->fpu.native_bank_get(n))) *
                       1099511628211ull;
        const u32 source_eip = cpu->active_cached_block
                                   ? cpu->active_cached_block->start_linear -
                                         cpu->segd[SEG_CS].base
                                   : 0;
        fprintf(stderr,
                "[BOUNDARY] CI c=%llu cpu=%llu src=%08x eip=%08x dl=%d ne=%lld xt=%u tags=%04x "
                "xh=%016llx xwide=%02x charge=%u bias=%lld live=%u\n",
                static_cast<unsigned long long>(*cpu->cached_chain_master_cycles),
                static_cast<unsigned long long>(cpu->cpu_clock()),
                source_eip, cpu->regs.EIP, deadline_reached ? 1 : 0,
                static_cast<long long>(next_event), cpu->fpu.top, x87_tags,
                static_cast<unsigned long long>(x87_hash), cpu->fpu.native_wide_mask,
                terminal->immediate0, static_cast<long long>(cpu->ci_clock_bias),
                cpu->ci_clock_source != nullptr);
        fputs("[BOUNDARY] XV", stderr);
        for (u32 n = 0; n < 8; n++)
            fprintf(stderr, " %u=%016llx", n,
                    static_cast<unsigned long long>(
                        std::bit_cast<u64>(cpu->fpu.native_bank_get(n))));
        fputc('\n', stderr);
        if (boundary.registers)
            fprintf(stderr,
                    "[BOUNDARY] REGS eip=%08x eax=%08x ebx=%08x ecx=%08x edx=%08x esi=%08x "
                    "edi=%08x ebp=%08x esp=%08x efl=%08x "
                    "raw=%u/%u/%u/%u/%u/%u mask=%016llx start=%08x reip=%u\n",
                    cpu->regs.EIP, cpu->regs.EAX, cpu->regs.EBX, cpu->regs.ECX, cpu->regs.EDX,
                    cpu->regs.ESI, cpu->regs.EDI, cpu->regs.EBP, cpu->regs.ESP,
                    cpu->regs.F.pack(), static_cast<u32>(cpu->regs.F.CF),
                    static_cast<u32>(cpu->regs.F.PF), static_cast<u32>(cpu->regs.F.AF),
                    static_cast<u32>(cpu->regs.F.ZF), static_cast<u32>(cpu->regs.F.SF),
                    static_cast<u32>(cpu->regs.F.OF),
                    static_cast<unsigned long long>(cpu->native_state_mask),
                    cpu->start_regs.EIP, cpu->restart_eip_only ? 1u : 0u);
        if (boundary.physical_word &&
            ++cpu->boundary_physical_tick % boundary.physical_word_period == 0)
            fprintf(stderr, "[BOUNDARY] PHYS %08x=%08x\n", *boundary.physical_word,
                    cpu->peek_phys32(*boundary.physical_word));
    }
#endif

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (boundary.force(*cpu->cached_chain_master_cycles)) {
        cpu->virtual_end() = true;
        return;
    }
#endif


    decoded_block *target = nullptr;
    u32 first_index = 0;
    bool indexed_resume = false;

    if (!target) {
        if (*cpu->cached_chain_master_cycles >= cpu->cached_chain_deadline ||
            (cpu->dynamic_poll_target && cpu->dynamic_poll_due())) {
            cpu->virtual_end() = true;
            return;
        }
        if constexpr (CheckSynchronousExit) {
            if (cpu->interrupt_inhibit || cpu->regs.F.TF || cpu->halted) {
                cpu->virtual_end() = true;
                return;
            }
        }

#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        if constexpr (UnifiedHostDispatch) {
            auto **slots = reinterpret_cast<void **>(cpu->native_host_dispatch_aperture);
            void *entry = __atomic_load_n(&slots[static_cast<u32>(cpu->segd[SEG_CS].base +
                                                                  cpu->regs.EIP)],
                                          __ATOMIC_ACQUIRE);
            auto *callable_slot = reinterpret_cast<cached_insfunc *>(
                static_cast<u8 *>(entry) - sizeof(cached_insfunc));
            cached_insfunc callable = *callable_slot;
            [[clang::musttail]] return callable(
                cpu, reinterpret_cast<decoded_cell *>(entry));
        }
#endif
        target = cpu->follow_cached_direct_link();
        if (!target) target = cpu->link_cached_block();
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
        if (!target) [[unlikely]]
            [[clang::musttail]] return cached_block_resolve_entry(cpu, terminal);
#endif
    }
    if (!target || target->cells.empty()) {
        cpu->virtual_end() = true;
        return;
    }
    // TF, RF or an inherited interrupt shadow: one instruction first, with its own interrupt
    // recognition.
    if (cpu->regs.F.TF || cpu->regs.F.RF || cpu->interrupt_inhibit || cpu->rf_pending_clear) {
        cpu->active_cached_block = target;
        [[clang::musttail]] return cached_sensitive_entry(cpu, target->cells.data());
    }
    cpu->active_cached_block = target;
    cpu->cached_block_start_eip = cpu->regs.EIP;
    cpu->cached_cell_index = 0;
    cpu->cached_cell_offset = 0;
    cpu->note_cached_block_entry(*target);
    cpu->cached_chain_host_mmu =
        !target->no_host_mmu &&
        (cpu->regs.CR0 & 0x80000000u) && !cpu->access_cpl_active() && cpu->host_mmu_cpl_admitted();
#if defined(PC_CI_RAW_ONLY)
    cpu->cached_chain_force_checked = target->no_host_mmu;
#else
    cpu->cached_chain_force_checked = false;
#endif
    if (target->native_live) [[unlikely]] {
        target = cpu->native_chain(target);
        if (!target) {
            if (cpu->native_bail_once) {
                fprintf(stderr, "[x86] fatal: native side exit lost its CI owner\n");
                abort();
            }
            return;
        }
    }
    if (cpu->native_burst_ci_cell != UINT32_MAX) {
        first_index = cpu->native_burst_ci_cell;
        cpu->native_burst_ci_cell = UINT32_MAX;
        indexed_resume = true;
    }
#if defined(PC_CI_RAW_ONLY)
    const bool ci_checked_memory = target->no_host_mmu;
#else
    constexpr bool ci_checked_memory = false;
#endif
    if (!indexed_resume &&
        (ci_checked_memory ||
         (cpu->native_state_mask & target->ci_required_mask) != 0)) {
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->ci_profile) [[unlikely]] {
            if (ci_checked_memory) cpu->ci_profile->chain_guard_no_host_mmu++;
            if ((cpu->native_state_mask & target->ci_required_mask) != 0)
                cpu->ci_profile->chain_guard_required_mask++;
        }
#endif

        cpu->cached_chain_force_checked = true;
    }
    cpu->set_ci_checked_policy(*target, cpu->cached_chain_force_checked);
    cpu->set_limited_cs_policy(*target, false);
#if defined(PC_CI_RUNTIME_PROFILES)
    cpu->note_ctrans_ci_block();
#endif
    decoded_cell *first = target->cells.data() + first_index;
    [[clang::musttail]] return X86_CI_CELL_TARGET(cpu, first)(cpu, first);
}

template<variants V>
template<u8 Opcode>
typename core<V>::cached_insfunc core<V>::resolve_esc_leaf(decoded_cell_build &cell, u8 subop) {
    if constexpr (traits::timing_p5 || traits::timing_p6) cell.deferred_eip = true;
    const auto entry = []<bool Register, u8 Subop, u8 Guard>() -> cached_insfunc {
        if constexpr (traits::timing_p5 || traits::timing_p6)
            return &core::template cached_x87<Opcode, Register, Subop, Guard>;
        else return &core::template cached_dispatch<
            &core::template esc_387_impl<Opcode, Register, Subop, Guard>, false, true, false,
            &core::template esc_387_impl<Opcode, Register, Subop, 0>, Guard != 0>;
    };
    const auto note_memory_guard = [&](u32 guard) {
#if defined(PC_CI_RUNTIME_PROFILES)
        if (ci_profile) ci_profile->x87_memory_guard_cells[guard]++;
#endif

        if (cached_guard_observer) cached_guard_observer[guard]++;
    };
#define X86_RESOLVE_ESC_LEAF(sub) \
    case sub: { \
        if (cell.ea.is_reg) \
            return entry.template operator()<true, sub, 0>(); \
        constexpr bool write = \
            ((Opcode == 0xD9 || Opcode == 0xDB || Opcode == 0xDD || Opcode == 0xDF) && \
             (sub == 2 || sub == 3 || sub == 7)) || \
            ((Opcode == 0xD9 || Opcode == 0xDD) && sub == 6); \
        /* The shared key selects raw operand access for every memory form, including */ \
        /* ED segments. An opcode hotness whitelist must not change translation lifetime. */ \
        { \
            const u32 seg = cell.seg_override >= 0 \
                                ? static_cast<u32>(cell.seg_override) \
                                : static_cast<u32>(cell.ea.default_seg); \
            const u32 seg_mask = 1u << seg; \
            if (add_ci_flat_host_mmu_guard( \
                    cell, write ? 0 : seg_mask, write ? seg_mask : 0)) { \
                note_memory_guard(1); \
                return entry.template operator()<false, sub, 1>(); \
            } \
            /* P5/P6 direct leaves take the ED guard for every form, as the flat guard */ \
            /* above; the generic esc_387_impl instantiates it for its hot forms only. */ \
            constexpr bool ed_guard = traits::timing_p5 || traits::timing_p6 || \
                (Opcode == 0xD8 && (sub == 0 || sub == 1 || sub == 4)) || \
                (Opcode == 0xD9 && (sub == 0 || sub == 3)); \
            if constexpr(ed_guard) { \
                if (add_ci_ed_memory_guard(cell, write)) { \
                    note_memory_guard(2); \
                    return entry.template operator()<false, sub, 2>(); \
                } \
            } \
        } \
        note_memory_guard(0); \
        return entry.template operator()<false, sub, 0>(); \
    }
    switch (subop) {
        X86_RESOLVE_ESC_LEAF(0);
        X86_RESOLVE_ESC_LEAF(1);
        X86_RESOLVE_ESC_LEAF(2);
        X86_RESOLVE_ESC_LEAF(3);
        X86_RESOLVE_ESC_LEAF(4);
        X86_RESOLVE_ESC_LEAF(5);
        X86_RESOLVE_ESC_LEAF(6);
        default: X86_RESOLVE_ESC_LEAF(7);
    }
#undef X86_RESOLVE_ESC_LEAF
}

template<variants V>
bool core<V>::add_ci_host_mmu_guard(decoded_cell_build &cell) {
    if (cell.force_checked || (cell.prefix_cycles & decoded_cell_checked_write)) return false;
#if defined(PC_CI_RAW_ONLY)
    if (!extended_mode_key_enabled || !software_mmu_enabled || !host_mmu_cpl_admitted()) return false;
    constexpr u64 required = NSM_HOST_MMU | NSM_AC_OFF;
    if ((native_capability_compute() & required) != required) return false;
    cell.ci_required_mask |= required;
    return true;
#else
    return false;
#endif
}

template<variants V>
bool core<V>::add_ci_flat_host_mmu_guard(decoded_cell_build &cell,
                                         u32 read_segments,
                                         u32 write_segments,
                                         u64 extra_required) {
    if (cell.force_checked || (cell.prefix_cycles & decoded_cell_checked_write)) return false;
#if defined(PC_CI_RAW_ONLY)
    // MOVS reads DS and writes ES.
    if (!extended_mode_key_enabled || !software_mmu_enabled || !host_mmu_cpl_admitted()) return false;
    u64 required = NSM_PG | NSM_HOST_MMU | NSM_AC_OFF | extra_required;
    for (u32 seg = 0; seg < 6; ++seg) {
        const u32 bit = 1u << seg;
        if (read_segments & bit) required |= NSM_FLAT0 << seg;
        if (write_segments & bit) required |= (NSM_FLAT0 | NSM_FLATW0) << seg;
    }
    if ((native_capability_compute() & required) != required) return false;
    cell.ci_required_mask |= required;
    return true;
#else
    return false;
#endif
}

template<variants V>
bool core<V>::add_ci_ed_host_mmu_guard(decoded_cell_build &cell,
                                         u32 read_segments, u32 write_segments,
                                         u64 extra_required) {
    if (cell.force_checked || (cell.prefix_cycles & decoded_cell_checked_write)) return false;
#if defined(PC_CI_RAW_ONLY)
    if (!extended_mode_key_enabled || !software_mmu_enabled || !host_mmu_cpl_admitted()) return false;
    u64 required = NSM_PG | NSM_HOST_MMU | NSM_AC_OFF | extra_required;
    for (u32 seg = 0; seg < 6; ++seg) {
        const u32 bit = 1u << seg;
        if (read_segments & bit) required |= NSM_ED0 << seg;
        if (write_segments & bit) required |= (NSM_ED0 | NSM_EDW0) << seg;
    }
    if ((native_capability_compute() & required) != required) return false;
    cell.ci_required_mask |= required;
    return true;
#else
    return false;
#endif
}

template<variants V>
bool core<V>::add_ci_memory_guard(decoded_cell_build &cell, bool write) {
    if (cell.force_checked || (cell.prefix_cycles & decoded_cell_checked_write)) return false;
    if (!extended_mode_key_enabled) return false;
#if defined(PC_CI_RAW_ONLY)
    if (!host_mmu_cpl_admitted()) return false;
#else
    if (cpl() != 3) return false;
#endif
    const u32 seg = cell.seg_override < 0
                        ? static_cast<u32>(cell.ea.default_seg)
                        : static_cast<u32>(cell.seg_override);
    u64 required = NSM_PG | NSM_AC_OFF | (NSM_FLAT0 << seg);
    if (write) required |= NSM_FLATW0 << seg;
#if defined(PC_CI_RAW_ONLY)
    required |= NSM_HOST_MMU;
#endif
    if (!software_mmu_enabled ||
        (native_capability_compute() & required) != required)
        return false;
    cell.ci_required_mask |= required;
    return true;
}

template<variants V>
bool core<V>::add_ci_ed_memory_guard(decoded_cell_build &cell, bool write) {
    if (cell.force_checked || (cell.prefix_cycles & decoded_cell_checked_write)) return false;
    if (!extended_mode_key_enabled) return false;
#if defined(PC_CI_RAW_ONLY)
    if (!host_mmu_cpl_admitted()) return false;
#else
    if (cpl() != 3) return false;
#endif
    const u32 seg = cell.seg_override < 0
                        ? static_cast<u32>(cell.ea.default_seg)
                        : static_cast<u32>(cell.seg_override);
    u64 required = NSM_PG | NSM_AC_OFF | (NSM_ED0 << seg);
    if (write) required |= NSM_EDW0 << seg;
#if defined(PC_CI_RAW_ONLY)
    required |= NSM_HOST_MMU;
#endif
    if (!software_mmu_enabled ||
        (native_capability_compute() & required) != required)
        return false;
    cell.ci_required_mask |= required;
    return true;
}

template<variants V>
typename core<V>::cached_insfunc core<V>::resolve_limited_cs_interior_exec(
    decoded_cell_build &cell) {
    if (cell.has_lock || (cell.prefix_cycles & decoded_cell_shadow_successor)) return nullptr;
    if (ci_limited_relative_branch(cell)) return resolve_control_exec(cell);
    const bool stack = (cell.opcode >= 0x50 && cell.opcode <= 0x61) ||
        cell.opcode == 0x68 || cell.opcode == 0x6A ||
        cell.opcode == 0xC8 || cell.opcode == 0xC9;
    if (stack) {
        const bool checked = cell.force_checked;
        const bool simple_stack = (cell.opcode >= 0x50 && cell.opcode <= 0x5F) ||
                                  cell.opcode == 0x68 || cell.opcode == 0x6A;
        if (!simple_stack ||
            (cell.prefix_cycles & (decoded_cell_checked_memory | decoded_cell_checked_write)))
            cell.force_checked = true;
        const auto direct = resolve_control_exec(cell);
        cell.force_checked = checked;
        return direct;
    }
    const u8 seg = (cell.modrm >> 3) & 7;
    const bool segment =
        (cell.opcode == 0x8E && (seg == SEG_ES || seg == SEG_DS ||
                                 seg == SEG_FS || seg == SEG_GS)) ||
        (cell.opcode == 0x8C && seg <= SEG_GS) ||
        cell.opcode == 0x06 || cell.opcode == 0x07 ||
        cell.opcode == 0x0E || cell.opcode == 0x1E || cell.opcode == 0x1F ||
        (cell.opcode == 0x0F && (cell.opcode2 == 0xA0 || cell.opcode2 == 0xA1 ||
                                 cell.opcode2 == 0xA8 || cell.opcode2 == 0xA9));
    if (segment) return resolve_segment_exec(cell);
    if (const auto direct = resolve_scalar_exec(cell)) {
        cell.deferred_eip = true;
        return direct;
    }
    return resolve_register_exec(cell);
}

template<variants V>
typename core<V>::cached_insfunc core<V>::resolve_cell_exec(decoded_cell_build &cell) {
    if ((cell.opcode == 0x89 || cell.opcode == 0x8B) && cell.osize32 &&
        cell.has_ea && !cell.ea.is_reg && cell.ea.address32 &&
        cell.ea.base < 8 && cell.ea.index == 0xFF) {
        const u32 seg = cell.seg_override < 0
            ? static_cast<u32>(cell.ea.default_seg)
            : static_cast<u32>(cell.seg_override);
        cell.immediate0 = static_cast<u32>(cell.ea.base) * 4u | (seg << 8);
    }
    cell.deferred_eip = false;
    const auto generic = [&]() -> cached_insfunc {
        if constexpr (traits::timing_p5 || traits::timing_p6) {
            const u8 op = cell.opcode & 0xFE;
            if (op == 0xA4 || op == 0xA6 || op == 0xAA || op == 0xAC ||
                op == 0xAE || op == 0x6C || op == 0x6E)
                cell.deferred_eip = true;
        }
        return resolve_generic_cell_exec(cell);
    };
    if (cell.prefix_cycles & decoded_cell_shadow_successor) {
        cell.ci_required_mask = 0;
        return generic();
    }
    if (const auto direct = resolve_memory_exec(cell)) {
        cell.deferred_eip = true;
        return direct;
    }
    const bool cs_limited = cell.owner_cs_limited >= 0 ? cell.owner_cs_limited != 0
                                                       : segd[SEG_CS].limit != UINT32_MAX;
    if (cs_limited) {
        if (resolve_limited_cs_interior_exec(cell))
            return generic();
        cell.ci_required_mask = 0;
        return generic();
    }
    if (const auto direct = resolve_control_exec(cell)) return direct;
    if (const auto direct = resolve_system_exec(cell)) return direct;
    if (const auto direct = resolve_segment_exec(cell)) return direct;
    if (const auto direct = resolve_far_exec(cell)) return direct;
    if (const auto direct = resolve_string_exec(cell)) return direct;
    if (const auto direct = resolve_simd_exec(cell)) {
        cell.deferred_eip = true;
        return direct;
    }
    if (const auto direct = resolve_x87_exec(cell)) return direct;
    if (const auto direct = resolve_scalar_exec(cell)) {
        cell.deferred_eip = true;
        return cell.force_checked ? resolve_generic_cell_exec(cell) : direct;
    }
    if (const auto direct = resolve_register_exec(cell)) {
        return cell.force_checked ? resolve_generic_cell_exec(cell) : direct;
    }
    return generic();
}

template<variants V>
constexpr typename core<V>::insfunc core<V>::primary_opcode_handler(u32 op) {
    insfunc f;
    if (op < 0x40) {
        u32 form = op & 7;
        if (form < 6) f = &core::ins_alu_rm_r;
        else if (op == 0x0F && traits::isa286) f = &core::ins_0f;
        else if (op < 0x20) f = &core::ins_alu_seg_pushpop;
        else f = &core::ins_bcd_adjust; // 26/2E/36/3E are prefixes
    } else if (op < 0x50) f = &core::ins_inc_dec_r16;
    else if (op < 0x58) f = &core::ins_push_r16;
    else if (op < 0x60) f = &core::ins_pop_r16;
    else if (op < 0x70 && traits::isa186) switch (op) {
        case 0x60: f = &core::ins_pusha; break;
        case 0x61: f = &core::ins_popa; break;
        case 0x62: f = &core::ins_bound; break;
        case 0x63: f = &core::ins_arpl; break; // ARPL (PM only; #UD in real/V86)
        case 0x68:
        case 0x6A: f = &core::ins_push_imm; break;
        case 0x69:
        case 0x6B: f = &core::ins_imul_imm; break;
        case 0x6C:
        case 0x6D: f = &core::ins_ins; break;
        case 0x6E:
        case 0x6F: f = &core::ins_outs; break;
        default: f = &core::ins_ud; break; // 64-67 reserved
    }
    else if (op < 0x80) f = &core::ins_jcc; // 60-6F alias 70-7F on 808x
    else switch (op) {
        case 0x80:
        case 0x81:
        case 0x82:
        case 0x83: f = &core::ins_grp1; break;
        case 0x84:
        case 0x85: f = &core::ins_test_rm_r; break;
        case 0x86:
        case 0x87: f = &core::ins_xchg_rm_r; break;
        case 0x88:
        case 0x89:
        case 0x8A:
        case 0x8B: f = &core::ins_mov_rm_r; break;
        case 0x8C:
        case 0x8E: f = &core::ins_mov_rm_seg; break;
        case 0x8D: f = &core::ins_lea; break;
        case 0x8F: f = &core::ins_pop_rm; break;
        case 0x90:
        case 0x91:
        case 0x92:
        case 0x93:
        case 0x94:
        case 0x95:
        case 0x96:
        case 0x97: f = &core::ins_xchg_ax_r; break;
        case 0x98: f = &core::ins_cbw; break;
        case 0x99: f = &core::ins_cwd; break;
        case 0x9A: f = &core::ins_call_far; break;
        case 0x9B: f = &core::ins_wait; break;
        case 0x9C: f = &core::ins_pushf; break;
        case 0x9D: f = &core::ins_popf; break;
        case 0x9E: f = &core::ins_sahf; break;
        case 0x9F: f = &core::ins_lahf; break;
        case 0xA0:
        case 0xA1:
        case 0xA2:
        case 0xA3: f = &core::ins_mov_ax_moffs; break;
        case 0xA4:
        case 0xA5: f = &core::ins_movs; break;
        case 0xA6:
        case 0xA7: f = &core::ins_cmps; break;
        case 0xA8:
        case 0xA9: f = &core::ins_test_a_imm; break;
        case 0xAA:
        case 0xAB: f = &core::ins_stos; break;
        case 0xAC:
        case 0xAD: f = &core::ins_lods; break;
        case 0xAE:
        case 0xAF: f = &core::ins_scas; break;
        case 0xB0:
        case 0xB1:
        case 0xB2:
        case 0xB3:
        case 0xB4:
        case 0xB5:
        case 0xB6:
        case 0xB7:
        case 0xB8:
        case 0xB9:
        case 0xBA:
        case 0xBB:
        case 0xBC:
        case 0xBD:
        case 0xBE:
        case 0xBF: f = &core::ins_mov_r_imm; break;
        case 0xC0:
        case 0xC1: f = traits::isa186 ? &core::ins_grp2_imm : &core::ins_ret_near; break;
        case 0xC2:
        case 0xC3: f = &core::ins_ret_near; break;
        case 0xC4:
        case 0xC5: f = &core::ins_les_lds; break;
        case 0xC6:
        case 0xC7: f = &core::ins_mov_rm_imm; break;
        case 0xC8: f = traits::isa186 ? &core::ins_enter : &core::ins_ret_far; break;
        case 0xC9: f = traits::isa186 ? &core::ins_leave : &core::ins_ret_far; break;
        case 0xCA:
        case 0xCB: f = &core::ins_ret_far; break;
        case 0xCC: f = &core::ins_int3; break;
        case 0xCD: f = &core::ins_int_imm; break;
        case 0xCE: f = &core::ins_into; break;
        case 0xCF: f = &core::ins_iret; break;
        case 0xD0:
        case 0xD1:
        case 0xD2:
        case 0xD3: f = &core::ins_grp2; break;
        case 0xD4: f = &core::ins_aam; break;
        case 0xD5: f = &core::ins_aad; break;
        case 0xD6: f = &core::ins_salc; break;
        case 0xD7: f = &core::ins_xlat; break;
        case 0xD8:
        case 0xD9:
        case 0xDA:
        case 0xDB:
        case 0xDC:
        case 0xDD:
        case 0xDE:
        case 0xDF: f = &core::ins_esc; break;
        case 0xE0:
        case 0xE1:
        case 0xE2: f = &core::ins_loop; break;
        case 0xE3: f = &core::ins_jcxz; break;
        case 0xE4:
        case 0xE5: f = &core::ins_in_imm; break;
        case 0xE6:
        case 0xE7: f = &core::ins_out_imm; break;
        case 0xE8: f = &core::ins_call_near; break;
        case 0xE9: f = &core::ins_jmp_near; break;
        case 0xEA: f = &core::ins_jmp_far; break;
        case 0xEB: f = &core::ins_jmp_short; break;
        case 0xEC:
        case 0xED: f = &core::ins_in_dx; break;
        case 0xEE:
        case 0xEF: f = &core::ins_out_dx; break;
        case 0xF1: f = traits::isa386 ? &core::ins_int1 : &core::ins_wait; break; // pre-386: prefix
        case 0xF4: f = &core::ins_hlt; break;
        case 0xF5: f = &core::ins_cmc; break;
        case 0xF6:
        case 0xF7: f = &core::ins_grp3; break;
        case 0xF8:
        case 0xF9:
        case 0xFA:
        case 0xFB:
        case 0xFC:
        case 0xFD: f = &core::ins_flagop; break;
        case 0xFE: f = &core::ins_grp4; break;
        case 0xFF: f = &core::ins_grp5; break;
        default: f = &core::ins_wait; break;
    }
    return f;
}

template<variants V>
typename core<V>::cached_insfunc core<V>::resolve_generic_cell_exec(
    const decoded_cell_build &cell, bool single) {
    return cell.force_checked ? resolve_generic_cell_exec_policy<true>(cell, single)
                              : resolve_generic_cell_exec_policy<false>(cell, single);
}

template<variants V>
template<bool Checked>
typename core<V>::cached_insfunc core<V>::resolve_generic_cell_exec_policy(
    const decoded_cell_build &cell, bool single) {
    static constexpr auto entry = []<size_t I, bool Prepare, bool Single, bool Shadow>() -> cached_insfunc {
        constexpr bool has_ea = opcode_takes_modrm(I) || (I == 0x0F && traits::isa286);
        return &core::template cached_dispatch <
            &core::template ins_cached_generic<primary_opcode_handler(I)>,
            false, false, Prepare && has_ea,
            &core::template ins_cached_generic<primary_opcode_handler(I)>,
            false, Single, Shadow, Checked > ;
    };
    static constexpr auto table = []<bool Prepare, bool Single, bool Shadow, size_t... I>(std::index_sequence<I...>) {
        return std::array<cached_insfunc, sizeof...(I)>{
            entry.template operator()<I, Prepare, Single, Shadow>()...};
    };
    static constexpr auto plain = table.template operator()<false, false, false>(std::make_index_sequence<256>{});
    static constexpr auto prepared = table.template operator()<true, false, false>(std::make_index_sequence<256>{});
    static constexpr auto single_plain = table.template operator()<false, true, false>(std::make_index_sequence<256>{});
    static constexpr auto single_prepared = table.template operator()<true, true, false>(std::make_index_sequence<256>{});
    static constexpr auto shadow_plain = table.template operator()<false, false, true>(std::make_index_sequence<256>{});
    static constexpr auto shadow_prepared = table.template operator()<true, false, true>(std::make_index_sequence<256>{});
    if (single) return cell.has_ea && cell.opcode != 0x8F
        ? single_prepared[cell.opcode] : single_plain[cell.opcode];
    if (cell.prefix_cycles & decoded_cell_shadow_successor)
        return cell.has_ea && cell.opcode != 0x8F
            ? shadow_prepared[cell.opcode] : shadow_plain[cell.opcode];
    return cell.has_ea && cell.opcode != 0x8F
        ? prepared[cell.opcode] : plain[cell.opcode];
}
