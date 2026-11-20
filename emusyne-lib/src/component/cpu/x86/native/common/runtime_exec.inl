#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
template<variants V>
void core<V>::trace_native_ci_clock(const char *kind, u32 prefix) {
    const auto *cpu = this;
    const auto &window = execution_options.boundary_diagnostics.trace;
    const u64 master = *cpu->cached_chain_master_cycles;
    if (!window || !window->contains(master)) return;
    fprintf(stderr, "[CLOCK-CROSS] %s master=%llu cpu=%llu raw=%llu bias=%lld live=%u "
                    "eip=%08x owner=%08x index=%u native-prefix=%u ci-prefix=%u\n", kind,
            (unsigned long long)master, (unsigned long long)cpu->cpu_clock(),
            (unsigned long long)cpu->cycles, (long long)cpu->ci_clock_bias,
            cpu->ci_clock_source != nullptr, cpu->regs.EIP,
            cpu->active_cached_block ? cpu->active_cached_block->start_linear : 0,
            cpu->native_burst_ci_cell, cpu->cached_chain_settled_cycles, prefix);
}
#endif

template<variants V>
typename core<V>::decoded_block *core<V>::native_chain(decoded_block *block) {
    end_ci_clock();
    auto *target = native_chain_impl<false>(block, nullptr);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    trace_native_ci_clock("chain-return");
#endif
    begin_ci_clock(cached_chain_master_cycles);
    if (target) {
        cached_chain_force_checked = cached_chain_force_checked || target->no_host_mmu ||
            (native_state_mask & target->ci_required_mask) != 0;
        set_ci_checked_policy(*target, cached_chain_force_checked);
    }
    return target;
}

#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
template<variants V>
typename core<V>::decoded_block *core<V>::native_published_chain(void *entry) requires(hot_slow) {
    auto *owner = *reinterpret_cast<decoded_block **>(static_cast<u8 *>(entry) - 16);
    end_ci_clock();
    auto *target = native_chain_impl<true>(owner, entry);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    trace_native_ci_clock("published-return");
#endif
    begin_ci_clock(cached_chain_master_cycles);
    if (target) {
        cached_chain_force_checked = cached_chain_force_checked || target->no_host_mmu ||
            (native_state_mask & target->ci_required_mask) != 0;
        set_ci_checked_policy(*target, cached_chain_force_checked);
    }
    return target;
}
#endif

template<variants V>
typename core<V>::decoded_block *core<V>::native_resume_chain(decoded_block *owner,
                                                               void *entry) requires(hot_slow) {
    end_ci_clock();
    auto *target = native_chain_impl<true>(owner, entry);
    begin_ci_clock(cached_chain_master_cycles);
    if (target) {
        cached_chain_force_checked = cached_chain_force_checked || target->no_host_mmu ||
            (native_state_mask & target->ci_required_mask) != 0;
        set_ci_checked_policy(*target, cached_chain_force_checked);
    }
    return target;
}

template<variants V>
template<bool Published>
typename core<V>::decoded_block *core<V>::native_chain_impl(
    decoded_block *block, void *entry) {
    if constexpr (!(traits::timing_p5 || traits::timing_p6)) {
        return block;
    } else {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        auto *nb = static_cast<typename J::native_block *>(block->native);
        if constexpr (!Published) {
            if (st && block->no_host_mmu) {
                auto *attached = static_cast<typename J::native_block *>(block->native);
                if (!attached || !attached->checked_memory) {
#if defined(PC_CI_RUNTIME_PROFILES)
                    J::note_admission_event(
                        st, attached,
                        attached ? J::AR_ENTRY_RAW_DEMOTE : J::AR_ENTRY_NOT_LIVE);
#endif
                    return block;
                }
            }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (execution_options.native_diagnostics.verify_mask && native_state_mask != native_mask_expected()) [[unlikely]] {
                fprintf(stderr,
                        "[x86-native] STALE DISPATCH MASK: have %016llx, state says %016llx (eip=%08x)\n",
                        static_cast<unsigned long long>(native_state_mask),
                        static_cast<unsigned long long>(native_mask_expected()), regs.EIP);
                abort();
            }
#endif
            const bool mask_miss = nb && (native_state_mask & nb->required_mask) != 0;
            if (!nb || rf_pending_clear || native_bail_once || mask_miss) {
#if defined(PC_CI_RUNTIME_PROFILES)
                const auto reason = !nb ? J::AR_ENTRY_NOT_LIVE
                    : rf_pending_clear  ? J::AR_ENTRY_RF
                    : native_bail_once  ? J::AR_ENTRY_BAIL_ONCE
                                       : J::AR_ENTRY_MASK;
                J::note_admission_event(st, nb, reason,
                                        mask_miss ? native_state_mask & nb->required_mask : 0);
#endif
                if (mask_miss) native_rebind_precision(*block, true);
                if (native_force_checked_ci_once) {
                    cached_chain_host_mmu = false;
                    cached_chain_force_checked = true;
                    native_force_checked_ci_once = false;
                }
                native_bail_once = false;
                st->entries_ci++;
                return block;
            }
            entry = nb->entry;
        }
    burst:
        clear_access_cpl();
        clear_cached_instruction_transients();
        virtual_end() = false;
        native_burst_ci = nullptr;
        native_burst_ci_cell = UINT32_MAX;
        native_dispatch_validation_owner = nullptr;
        native_burst_prev = nb;
        native_burst_prev_eip = regs.EIP;
        native_burst_exit_reason = 0;
        native_burst_exit_eip = 0;
        st->entries_native++;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        const u64 lockstep_retired0 = cached_chain_retired;
        const u32 lockstep_eip = regs.EIP;
        const bool lockstep_compare_only = st->diagnostics.replay.comparisons_only;
        bool lockstep_compare_match = !lockstep_compare_only;
        if (lockstep_compare_only) {
            for (u32 n = 0; n < nb->icount; ++n) {
                const auto &cell = nb->cells[n];
                const u8 op = cell.opcode;
                const u8 rf = static_cast<u8>((cell.modrm >> 3) & 7);
                if (((op == 0xD8 || op == 0xDC) &&
                     (rf == X87::OP_cmp || rf == X87::OP_cmpp)) ||
                    (op == 0xDE && cell.modrm == 0xD9)) {
                    lockstep_compare_match = true;
                    break;
                }
            }
        }
        const bool lockstep_this = st->diagnostics.replay.enabled &&
            cycles >= st->diagnostics.replay.after_cycle &&
            (!st->diagnostics.replay.x87 || (nb->required_mask & NSM_FPU_OK)) &&
            lockstep_compare_match &&
            (!st->diagnostics.replay.once || !nb->lockstep_checked_once) &&
            st->diagnostics.replay.selects(lockstep_eip);
        if (lockstep_this) {
            if (st->diagnostics.replay.once) nb->lockstep_checked_once = true;
            native_lockstep_begin(nb->key.byte_span, !st->diagnostics.replay.linked);
            native_lockstep->host_code = nb->para_body ? nb->para_body : nb->machine_code;
            native_lockstep->host_code_len = nb->para_body ? nb->para_bytes : nb->machine_code_len;
        }
        if (st->diagnostics.para_check && nb->para_body && !nb->region && !nb->lockstep_checked_once &&
            cycles >= st->diagnostics.para_check_after) {
            nb->lockstep_checked_once = true;
            const bool x87 = (nb->required_mask & NSM_FPU_OK) != 0;
            bool plain = !x87, undefined_flags = false, imul = false;
            for (u32 n = 0; n < nb->icount; ++n) {
                const auto &c = nb->cells[n];
                plain &= !c.rep;
                imul |= (c.opcode == 0x69 || c.opcode == 0x6B || (c.opcode == 0x0F && c.opcode2 == 0xAF) ||
                         (c.opcode == 0xF7 && ((c.modrm >> 3) & 7) == 5)) && c.osize32;
                // An instruction leaving status flags architecturally undefined
                const u8 op = c.opcode, op2 = c.opcode2, sub = static_cast<u8>((c.modrm >> 3) & 7);
                undefined_flags |= ((op == 0xF6 || op == 0xF7) && sub >= 4) || op == 0x69 || op == 0x6B ||
                    op == 0xC0 || op == 0xC1 || (op >= 0xD0 && op <= 0xD5) || op == 0x27 || op == 0x2F ||
                    op == 0x37 || op == 0x3F ||
                    (op == 0x0F && (op2 == 0xAF || op2 == 0xBC || op2 == 0xBD || op2 == 0xA3 || op2 == 0xAB ||
                                    op2 == 0xB3 || op2 == 0xBB || op2 == 0xBA || op2 == 0xA4 || op2 == 0xA5 ||
                                    op2 == 0xAC || op2 == 0xAD));
            }
            if (plain) para_check_begin(nb->icount, nb->key.byte_span, nb->para_body, nb->para_bytes,
                                        undefined_flags, imul);
            else para_check_skip(x87, !x87, regs.EIP, imul);
        }
#endif
        native_ret_sp = 0;
        native_ret_fill_rec = nullptr;
        native_clock_bias = cycles - *cached_chain_master_cycles;
#if defined(EMUSYNE_X64_PARA)
        native_fault_pins_published = false;
#endif
        wait_cycle_from = 0;
        native_executing = true;
#if X86_JIT_GPR_PIN
        native_gpr_pins_live = true;
#endif
#if defined(EMUSYNE_X64_PARA)
        const bool host_x87_burst = st->x64_host_x87 && fpu.mode != 2;
        native_host_x87_enabled = host_x87_burst;
        native_host_x87_dirty = false;
        native_c_mxcsr = __builtin_ia32_stmxcsr();
#endif
#if   X86_JIT_GPR_PIN
        #if defined(EMUSYNE_X64_PARA)
        x86_jit_enter(reinterpret_cast<x86_native_fn>(st->driver), this, entry,
                      host_x87_burst, native_host_x87_guest, native_host_x87_ambient);
        #else
        x86_jit_enter(reinterpret_cast<x86_native_fn>(st->driver), this, entry);
        #endif
#else
        #if defined(EMUSYNE_X64_PARA)
        x86_jit_enter(reinterpret_cast<x86_native_fn>(st->driver), this, entry,
                      host_x87_burst, native_host_x87_guest, native_host_x87_ambient);
        #else
        x86_jit_enter(reinterpret_cast<x86_native_fn>(st->driver), this, entry);
        #endif
#endif
#if defined(EMUSYNE_X64_PARA)
        if (native_host_x87_dirty) abort();
        native_host_x87_enabled = false;
#endif
#if X86_JIT_GPR_PIN
        native_gpr_pins_live = false;
#endif
        native_executing = false;
        if (native_store_promotion_count) [[unlikely]] native_drain_store_promotions();
#if defined(EMUSYNE_X64_PARA)
        if (native_source_exit_pending) [[unlikely]] host_mmu_clear_source_exit();
#endif
        if (code_write_census && native_burst_ci && native_burst_ci_cell != UINT32_MAX) [[unlikely]] {
            const auto *owner = static_cast<const decoded_block *>(native_burst_ci);
            const u32 cell = native_burst_ci_cell;
            auto &site = coverage_ci_exit[(static_cast<u64>(owner->start_linear) << 16) | (cell & 0xFFFFu)];
            site.entries++;
            site.cs = regs.CS;
            site.mode = owner->mode;
            if (cell < owner->cells.size()) {
                const auto &dc = owner->cells[cell];
                site.opcode = dc.opcode == 0x0F ? static_cast<u16>(0x100u + dc.opcode2) : dc.opcode;
                if ((dc.opcode >= 0xa4 && dc.opcode <= 0xa7) || (dc.opcode >= 0xaa && dc.opcode <= 0xaf))
                    string_ci_exit_class[regs.F.DF ? 0 :
                        !dc.asize32 && dc.rep && (regs.ECX >> 16) ? 1 : 2]++;
            }
        }
        if (native_para_exit_request) [[unlikely]] {
            const u8 request = native_para_exit_request;
            native_para_exit_request = 0;
            if (request & 2u) native_mask_refresh();
            if (request & 1u) request_pending_interrupt_boundary();
        }
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
        if (native_burst_ci && !native_burst_prev &&
            native_burst_ci_cell == UINT32_MAX) {
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
#if defined(PC_CI_RUNTIME_PROFILES)
            if (st->stats) st->host_dispatch_ci_handoffs++;
#endif
#endif
            auto *target = static_cast<decoded_block *>(native_burst_ci);
            auto *handoff_nb = target
                ? static_cast<typename J::native_block *>(target->native) : nullptr;
            const u64 rejected_bits = handoff_nb
                ? native_state_mask & handoff_nb->required_mask : 0;
#if defined(PC_CI_RUNTIME_PROFILES)
            J::note_admission_event(
                st, handoff_nb,
                rejected_bits ? J::AR_GENERATED_GUARD : J::AR_SIDE_EXIT,
                rejected_bits);
#endif

            const u32 linear = segd[SEG_CS].base + regs.EIP;
            const auto *guarded = target;
            if (!target->valid || target->cells.empty() || target->start_linear != linear ||
                target->mode != cached_block_mode() ||
                (!physical_block_cache_enabled && target->mapping_epoch != mapping_epoch)) {
                active_cached_block = nullptr;
                target = link_cached_block();
            }
            if (!target || target->cells.empty()) {
                native_burst_ci = nullptr;
                native_burst_exit_reason = 4;
                native_burst_exit_eip = regs.EIP;
            } else {
                if constexpr (Published) {
                    if (rejected_bits) native_rebind_precision(*target, true);
                }
                active_cached_block = target;
                cached_block_start_eip = regs.EIP;
                cached_cell_index = 0;
                cached_cell_offset = 0;
                const bool fetch_a_was_missing = note_cached_block_entry(*target);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                const auto *handoff_live = target->native_live
                    ? static_cast<const typename J::native_block *>(target->native) : nullptr;
                const bool raw_stale = handoff_live && handoff_live->state == 1 &&
                    handoff_live->entry && native_host_dispatch_aperture &&
                    static_cast<void *const *>(native_host_dispatch_aperture)[linear] !=
                        handoff_live->entry &&
                    (native_state_mask &
                     (handoff_live->required_mask & ~J::host_dispatch_volatile_mask)) == 0 &&
                    !(target->no_host_mmu && !handoff_live->checked_memory) &&
                    cached_block_fetch_proven(*target);
                if (fetch_a_was_missing || raw_stale) native_publish_dispatch(*target);
#else
#endif
                if (target == guarded && rejected_bits &&
                    !(rejected_bits & ~J::host_dispatch_volatile_mask)) {
                    if (rejected_bits == NSM_FPU_OK) native_publish_dispatch(*target);
                    if constexpr (!Published)
                        if (rejected_bits & (NSM_X87_NARROW | NSM_X87_WIDE | NSM_FP32 | NSM_FP64))
                            native_rebind_precision(*target, true);
                    void *resume = nullptr;
                    if (target->native_live && target->native != handoff_nb) {
                        const auto *bound = static_cast<const typename J::native_block *>(target->native);
                        if (bound->state == 1 && bound->entry && !(native_state_mask & bound->required_mask)) {
                            resume = bound->entry;
                            st->guard_rebound_resumes++;
                        }
                    }
                    if (!resume && (resume = native_copied_continuation(*target, 0))) st->guard_copied_resumes++;
                    if (resume) {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
                        if (lockstep_this)
                            native_lockstep_finish(cached_chain_retired - lockstep_retired0, lockstep_eip);
                        else if (native_lockstep && native_lockstep->active)
                            native_lockstep_finish(cached_chain_retired - native_lockstep->primary_retired0,
                                                   native_lockstep->before.regs.EIP);
                        para_check_finish();
#endif
                        block = target;
                        nb = static_cast<typename J::native_block *>(target->native);
                        entry = resume;
                        goto burst;
                    }
                }
                cached_chain_host_mmu =
                    !target->no_host_mmu && (regs.CR0 & 0x80000000u) &&
                    !access_cpl_active() && host_mmu_cpl_admitted();
                cached_chain_force_checked = false;
                st->entries_ci++;
                native_burst_ci = target;
            }
        }
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (lockstep_this)
            native_lockstep_finish(cached_chain_retired - lockstep_retired0, lockstep_eip);
        else if (native_lockstep && native_lockstep->active)
            native_lockstep_finish(cached_chain_retired - native_lockstep->primary_retired0,
                                   native_lockstep->before.regs.EIP);
        para_check_finish();
#endif
        auto *result = static_cast<decoded_block *>(native_burst_ci);
        native_drain_checked_demotions();
        if (guest_reset_pending) {
            virtual_end() = true;
            return nullptr;
        }
        if (native_cap_reset_pending) {
            native_cap_reset_pending = false;
            native_reset();
        }
        return result;
    }
}

template<variants V>
u64 core<V>::native_burst_step(void *source, u32 source_eip) {
    if constexpr (!(traits::timing_p5 || traits::timing_p6)) {
        return 0;
    } else {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (native_lockstep && bus_ptr == this && !st->diagnostics.replay.linked) {
            virtual_end() = true;
            return 0;
        }
        if (native_lockstep && native_lockstep->active && st->diagnostics.replay.instruction_limit &&
            cached_chain_retired - native_lockstep->primary_retired0 >=
                st->diagnostics.replay.instruction_limit) {
            virtual_end() = true;
            return 0;
        }
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
        if (native_bail_once && native_burst_ci_cell != UINT32_MAX) {
            auto *target = static_cast<decoded_block *>(native_burst_ci);
            const u32 index = native_burst_ci_cell;
            if (std::exchange(native_sse_cold_exit, false) && target && target->native)
                native_note_sse_cold_exit(target->native, index);
            u32 byte_offset = 0;
            u32 static_prefix = 0;
            u32 retired_prefix = 0;
            bool valid = target && target->mode == cached_block_mode() &&
                         target->instruction_prefix(index, byte_offset, static_prefix, retired_prefix);
            if (valid) {
                const u32 linear = segd[SEG_CS].base + regs.EIP;
                valid = target->start_linear + byte_offset == linear &&
                        cached_chain_settled_cycles <= static_prefix;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
                valid = valid && cached_chain_settled_cells == retired_prefix;
#endif
            }
            if (valid) {
                active_cached_block = target;
                cached_block_start_eip = regs.EIP - byte_offset;
                cached_cell_index = index;
                cached_cell_offset = byte_offset;
                cached_chain_host_mmu =
                    !target->no_host_mmu &&
                    (regs.CR0 & 0x80000000u) && !access_cpl_active() && host_mmu_cpl_admitted();
                cached_chain_force_checked = cached_chain_force_checked ||
                    native_force_checked_ci_once || target->no_host_mmu ||
                    (native_state_mask & target->ci_required_mask) != 0;
                native_force_checked_ci_once = false;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
                trace_native_ci_clock("indexed-before", static_prefix);
#endif
                cached_chain_settled_cycles = 0;
                cycles -= static_prefix;
                native_bail_once = false;
                native_burst_prev = nullptr;
                const u32 cell_eip = regs.EIP;
                regs.EIP = cached_block_start_eip;
                if (void *copied = native_copied_continuation(*target, index)) {
                    native_burst_ci = nullptr;
                    native_burst_ci_cell = UINT32_MAX;
                    return reinterpret_cast<u64>(copied);
                }
                regs.EIP = cell_eip;
                st->indexed_ci_resumes++;
                st->entries_ci++;
                return 0;
            }

            st->indexed_ci_resume_misses++;
            fprintf(stderr, "[x86] fatal: indexed native exit lost its CI owner\n");
#if defined(EMUSYNE_X64_PARA)
            fprintf(stderr, "[x86] indexed exit owner=%p index=%u eip=%08x cs-base=%08x "
                            "owner-linear=%08x owner-mode=%08x mode=%08x offset=%u "
                            "prefix=%u settled=%u cycles=%llu master=%llu\n",
                    static_cast<void *>(target), index, regs.EIP, segd[SEG_CS].base,
                    target ? target->start_linear : 0, target ? target->mode : 0, cached_block_mode(),
                    byte_offset, static_prefix, cached_chain_settled_cycles,
                    (unsigned long long)cycles, (unsigned long long)*cached_chain_master_cycles);
#endif
            abort();
        }
#endif
        if (virtual_end()) {
            st->bs_side++;
#if defined(PC_CI_RUNTIME_PROFILES)
            J::note_admission_event(st, nullptr, J::AR_SIDE_EXIT);
#endif
            native_burst_exit_reason = 1;
            native_burst_exit_eip = regs.EIP;
            return 0;
        }
        const auto deadline_reached = [this]() {
#if defined(EMUSYNE_X64_PARA)
            return *cached_chain_master_cycles >= cached_chain_deadline;
#else
            const i64 next_event = cached_chain_next_event ? *cached_chain_next_event : -1;
            return next_event >= 0
                ? static_cast<i64>(*cached_chain_master_cycles) >= next_event
                : *cached_chain_master_cycles >= cached_chain_fallback_deadline;
#endif
        };
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        const auto &boundary = st->boundary_diagnostics;
        if (boundary.trace && boundary.trace->contains(*cached_chain_master_cycles)) {
            const i64 next_event = cached_chain_next_event ? *cached_chain_next_event : -1;
            if (st->diagnostics.cfg_path_eip) {
#if defined(__aarch64__)
                u64 fpcr, fpsr;
                asm volatile("mrs %0, fpcr\nmrs %1, fpsr" : "=r"(fpcr), "=r"(fpsr) : : "memory");
                fprintf(stderr, "[CFG-PATH-FP] master=%llu eip=%08x fpcr=%016llx fpsr=%016llx "
                                "cw=%04x sw=%04x pending=%u\n",
                        (unsigned long long)*cached_chain_master_cycles, regs.EIP,
                        (unsigned long long)fpcr, (unsigned long long)fpsr,
                        fpu.cw, fpu.sw, u32(fpu.host_control_pending));
#endif
                const u64 count = st->cfg_path_count;
                const u64 retained = count > J::state::cfg_path_capacity
                    ? count - J::state::cfg_path_capacity : 0;
                const u64 first = std::max(st->cfg_path_dumped, retained);
                if (first < count)
                    fprintf(stderr, "[CFG-PATH-RING] owner=%08x first=%llu count=%llu dropped=%llu\n",
                            st->diagnostics.cfg_path_eip, (unsigned long long)first, (unsigned long long)count,
                            (unsigned long long)(first - st->cfg_path_dumped));
                for (u64 n = first; n < count; ++n) {
                    const auto &r = st->cfg_path[n & (J::state::cfg_path_capacity - 1)];
                    const u64 cycle = r.master + r.region + r.local_cycles;
                    if (!boundary.trace->contains(cycle)) continue;
                    fprintf(stderr, "[CFG-PATH] seq=%llu pc=%08x cell=%u bb=%u kind=%u "
                                    "master=%llu cpu=%llu region=%llu local=%u lhs=%016llx "
                                    "rhs=%016llx result=%08x\n",
                            (unsigned long long)n, r.pc, r.cell, r.block, r.kind,
                            (unsigned long long)r.master, (unsigned long long)r.cpu,
                            (unsigned long long)r.region, r.local_cycles,
                            (unsigned long long)r.lhs, (unsigned long long)r.rhs, r.result);
                }
                st->cfg_path_dumped = count;
            }
            u32 x87_tags = 0;
            u64 x87_hash = 1469598103934665603ull;
            for (u32 n = 0; n < 8; n++)
                x87_tags |= static_cast<u32>(fpu.tag[n]) << (n * 2);
            for (u32 n = 0; n < 8; n++)
                x87_hash = (x87_hash ^ std::bit_cast<u64>(fpu.native_bank_get(n))) *
                           1099511628211ull;
            fprintf(stderr,
                    "[BOUNDARY] BURST c=%llu cpu=%llu src=%08x eip=%08x dl=%d intr=%d "
                    "ne=%lld xt=%u tags=%04x xh=%016llx xwide=%02x\n",
                    static_cast<unsigned long long>(*cached_chain_master_cycles),
                    static_cast<unsigned long long>(cycles), source_eip, regs.EIP,
                    deadline_reached() ? 1 : 0, (pin_INTR && regs.F.IF) ? 1 : 0,
                    static_cast<long long>(next_event), fpu.top, x87_tags,
                    static_cast<unsigned long long>(x87_hash), fpu.native_wide_mask);
            fputs("[BOUNDARY] XV", stderr);
            for (u32 n = 0; n < 8; n++)
                fprintf(stderr, " %u=%016llx", n,
                        static_cast<unsigned long long>(
                            std::bit_cast<u64>(fpu.native_bank_get(n))));
            fputc('\n', stderr);
            if (boundary.registers)
                fprintf(stderr,
                        "[BOUNDARY] REGS eip=%08x eax=%08x ebx=%08x ecx=%08x edx=%08x esi=%08x "
                        "edi=%08x ebp=%08x esp=%08x efl=%08x "
                        "raw=%u/%u/%u/%u/%u/%u mask=%016llx start=%08x reip=%u\n",
                        regs.EIP, regs.EAX, regs.EBX, regs.ECX, regs.EDX, regs.ESI, regs.EDI,
                        regs.EBP, regs.ESP, regs.F.pack(), static_cast<u32>(regs.F.CF),
                        static_cast<u32>(regs.F.PF), static_cast<u32>(regs.F.AF),
                        static_cast<u32>(regs.F.ZF), static_cast<u32>(regs.F.SF),
                        static_cast<u32>(regs.F.OF),
                        static_cast<unsigned long long>(native_state_mask), start_regs.EIP,
                        restart_eip_only ? 1u : 0u);
            if (boundary.linear_memory && (!boundary.linear_memory->eip ||
                regs.EIP == *boundary.linear_memory->eip)) {
                const auto &ram_dump = *boundary.linear_memory;
                fprintf(stderr, "[BOUNDARY] RAM lin=%08x:", ram_dump.address);
                for (u32 n = 0; n < ram_dump.dwords; n++) {
                    u32 phys = 0;
                    const u32 lin = ram_dump.address + n * 4;
                    if (!(n & 7)) fprintf(stderr, "\n  %08x: ", lin);
                    if (peek_translate(lin, phys))
                        fprintf(stderr, "%08x@p%08x ", peek_phys32(phys), phys);
                    else
                        fputs("???????? ", stderr);
                }
                fputc('\n', stderr);
            }
            if (boundary.physical_hash) {
                const auto &hash_watch = *boundary.physical_hash;
                u64 h = 1469598103934665603ull;
                for (u32 n = 0; n < hash_watch.dwords; n++)
                    h = (h ^ peek_phys32(hash_watch.address + n * 4)) * 1099511628211ull;
                fprintf(stderr, "[BOUNDARY] PHASH %08x=%016llx\n", hash_watch.address,
                        static_cast<unsigned long long>(h));
            }
            if (boundary.physical_word &&
                ++boundary_physical_tick % boundary.physical_word_period == 0)
                fprintf(stderr, "[BOUNDARY] PHYS %08x=%08x\n", *boundary.physical_word,
                        peek_phys32(*boundary.physical_word));
        }
        if (boundary.force(*cached_chain_master_cycles)) {
            virtual_end() = true;
            return 0;
        }
#endif
        bool check_deadline = true;
#if X86_JIT_SOURCE_BOUNDARY
        check_deadline = false;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        check_deadline = st->diagnostics.replay.enabled;
#endif
#endif
        const bool yield_for_deadline =
            (check_deadline && deadline_reached()) || dynamic_break_pending ||
            (dynamic_poll_target && dynamic_poll_due());
        if (yield_for_deadline || interrupt_inhibit || regs.F.TF || halted) {
            if (yield_for_deadline) st->bs_deadline++;
#if defined(PC_CI_RUNTIME_PROFILES)
            else st->bs_flags++;
            J::note_admission_event(
                st, nullptr, yield_for_deadline ? J::AR_DEADLINE : J::AR_SYNC_FLAGS);
#endif
            native_burst_exit_reason = yield_for_deadline ? 2 : 3;
            native_burst_exit_eip = regs.EIP;
            virtual_end() = true;
            return 0;
        }
        auto *source_nb = static_cast<typename J::native_block *>(source);
#if defined(PC_CI_RUNTIME_PROFILES) && defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        void *const census_slot_before = st->stats && native_host_dispatch_aperture &&
                native_host_dispatch_user_key_valid
            ? __atomic_load_n(&static_cast<void **>(native_host_dispatch_aperture)
                                  [segd[SEG_CS].base + regs.EIP], __ATOMIC_ACQUIRE)
            : nullptr;
#endif
#if defined(X86_SLOW_PROFILE)
        if (slow_counts) slow_counts[slow_profile::resolver]++;
#endif
        if (!source_nb || (active_cached_block && active_cached_block->native != source_nb))
            active_cached_block = nullptr;
        auto *validation_owner =
            static_cast<decoded_block *>(native_dispatch_validation_owner);
        native_dispatch_validation_owner = nullptr;
#ifdef PC_CI_NATIVE_CCALL_PROFILE
        const bool profile_aperture_resolver = source_nb && !validation_owner;
#endif
        decoded_block *target = nullptr;
        if (validation_owner) {
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            if (cached_dispatch_validate(*validation_owner)) target = validation_owner;
#else
            const u32 linear = segd[SEG_CS].base + regs.EIP;
            u32 physical = 0;
            const u8 mode = cached_block_mode();
            bool identity = validation_owner->valid &&
                !validation_owner->cells.empty() &&
                validation_owner->start_linear == linear &&
                validation_owner->mode == mode &&
                (physical_block_cache_enabled ||
                 validation_owner->mapping_epoch == mapping_epoch) &&
                peek_translate(linear, physical) &&
                physical == validation_owner->physical_start;
            if (identity) {
#if defined(PC_CI_RUNTIME_PROFILES)
                if (block_current_profile) [[unlikely]]
                    block_current_profile->calls[2]++;
#endif

                code_revalidate_path = 5;
                if (cached_block_current(*validation_owner, physical, mode) !=
                    cached_block_stale)
                    target = validation_owner;
            }
#endif
            if (!target) active_cached_block = nullptr;
        }
        if (!target) {
            target = link_cached_block(false);
        }
        if (!target || target->cells.empty()) {
#if defined(PC_CI_RUNTIME_PROFILES)
            st->bs_linknull++;
            J::note_admission_event(st, nullptr, J::AR_LINK_NULL);
#endif
            native_burst_exit_reason = 4;
            native_burst_exit_eip = regs.EIP;
            return 0;
        }
        active_cached_block = target;
        cached_block_start_eip = regs.EIP;
        cached_cell_index = 0;
        cached_cell_offset = 0;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (native_lockstep && native_lockstep->active) {
            native_lockstep->boundaries.push_back({
                cached_chain_retired - native_lockstep->primary_retired0, regs.EIP,
                cached_chain_master_cycles ? *cached_chain_master_cycles : 0, regs});
            if (tlb)
                memcpy(native_lockstep->boundaries.back().tlb.data(), tlb.get(),
                       sizeof(tlb_entry) * 2048);
        }
#endif
        note_cached_block_entry(*target);
        cached_chain_host_mmu =
            !target->no_host_mmu && (regs.CR0 & 0x80000000u) &&
            !access_cpl_active() && host_mmu_cpl_admitted();
        cached_chain_force_checked = false;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (native_lockstep && native_lockstep->active)
            cached_chain_host_mmu = false;
#endif
        auto *nb = static_cast<typename J::native_block *>(target->native);
        const bool mask_miss = nb && (native_state_mask & nb->required_mask) != 0;
        const bool raw_demote = target->no_host_mmu && (!nb || !nb->checked_memory);
        if (!nb || raw_demote || rf_pending_clear || native_bail_once || mask_miss) {
#if defined(PC_CI_RUNTIME_PROFILES)
            if (!nb && st->admission_census) {
                typename J::link_not_live_reason detail = J::LNL_OTHER;
                if (!target->native_family) {
                    const auto key = logical_key_of(*target);
                    const auto found = st->cache.find(key);
                    detail = found != st->cache.end() && found->second &&
                                     found->second->compiled_linear != target->start_linear
                                 ? J::LNL_MIRROR_ALIAS
                                 : J::LNL_NO_FAMILY;
                } else {
                    auto *family = static_cast<typename J::native_family *>(
                        target->native_family);
                    const u8 pc = static_cast<u8>((fpu.cw >> 8) & 3);
                    const u8 variant = J::select_precision_variant(
                        st, family, pc, fpu.native_wide_mask != 0);
                    auto *selected = family->artifact[variant][family->memory_tier].get();
                    if (!selected) {
                        detail = J::LNL_NO_ARTIFACT;
                    } else if (selected->state == 1) {
                        detail = J::LNL_LIVE_UNPUBLISHED;
                    } else if (selected->state == 2) {
                        detail = J::LNL_REJECTED;
                        J::note_rejected_artifact_detail(st, selected);
                    } else {
                        const u8 async = selected->async_state.load(std::memory_order_relaxed);
                        detail = async == 1 ? J::LNL_IN_FLIGHT
                            : async == 2    ? J::LNL_COMPILED_UNADOPTED
                            : async == 3    ? J::LNL_REJECTED
                                         : J::LNL_COLD;
                    }
                }
                st->admission_frame.link_not_live[detail]++;
            }
            const auto reason = !nb ? J::AR_LINK_NOT_LIVE
                : raw_demote        ? J::AR_LINK_RAW_DEMOTE
                : rf_pending_clear  ? J::AR_LINK_RF
                : native_bail_once  ? J::AR_LINK_BAIL_ONCE
                                   : J::AR_LINK_MASK;
            J::note_admission_event(st, nb, reason,
                                    mask_miss ? native_state_mask & nb->required_mask : 0);
#endif
            if (mask_miss) native_rebind_precision(*target, true);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            if (validation_owner) native_publish_dispatch(*target);
#endif
            if (native_force_checked_ci_once) {
                cached_chain_host_mmu = false;
                cached_chain_force_checked = true;
                native_force_checked_ci_once = false;
            }
            native_bail_once = false;
#if defined(PC_CI_RUNTIME_PROFILES)
            if (!nb) st->bs_notlive++;
            else if (rf_pending_clear) st->bs_rf++;
            else st->bs_mask++;
#endif
            st->entries_ci++;
            native_burst_ci = target;
            native_burst_exit_reason = 5;
            native_burst_exit_eip = regs.EIP;
            return 0;
        }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (st->diagnostics.replay.enabled && cycles >= st->diagnostics.replay.after_cycle &&
            (!native_lockstep || !native_lockstep->active) &&
            st->diagnostics.replay.selects(regs.EIP) &&
            (!st->diagnostics.replay.x87 || (nb->required_mask & NSM_FPU_OK)) &&
            (!st->diagnostics.replay.once || !nb->lockstep_checked_once)) {
            if (st->diagnostics.replay.once) nb->lockstep_checked_once = true;
            native_lockstep_begin(nb->key.byte_span, !st->diagnostics.replay.linked);
            native_lockstep->host_code = nb->para_body ? nb->para_body : nb->machine_code;
            native_lockstep->host_code_len = nb->para_body ? nb->para_bytes : nb->machine_code_len;
        }
#endif
        if (void *rs_rec = native_ret_fill_rec) {
            native_ret_fill_rec = nullptr;
            if (native_ret_fill_eip == regs.EIP && code_page_version) {
                auto *rs_caller = static_cast<typename J::native_block *>(rs_rec);
                const u32 rp0 = nb->key.physical_start >> 12;
                const u32 rp1 = (nb->key.physical_start + nb->key.byte_span - 1) >> 12;
                if (rp0 == rp1
                    && rs_caller->owner_vp == &code_page_version[rp0]
                    ) {
                    rs_caller->redge_entry = nullptr;
                    rs_caller->redge_eip = regs.EIP;
                    rs_caller->redge_req = nb->required_mask;
                    rs_caller->redge_agen = fetch_a_link_epoch;
                    rs_caller->redge_vv = code_page_version[rp0];
                    rs_caller->redge_entry = nb->entry;
#if defined(PC_CI_RUNTIME_PROFILES)
                    st->rs_fills++;
#endif
                }
            }
        }
#if defined(PC_CI_NATIVE_CCALL_PROFILE) && \
    defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        bool profile_host_publish_attempted = false;
        bool profile_host_publish_succeeded = false;
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
        if (st->host_dispatch && host_dispatch_publish && code_page_version) {
            const u32 hp0 = nb->key.physical_start >> 12;
            const u32 hp1 = (nb->key.physical_start + nb->key.byte_span - 1) >> 12;
            if (hp0 != hp1
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                || (native_host_dispatch_kernel_hot && ((nb->key.mode >> 3) & 3u) == 0)
#endif
                ) {
                native_publish_dispatch(*target);
            } else {
            u64 volatile_req = 0;
#if !defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            volatile_req |=
                NSM_FPU_OK | NSM_FP32 | NSM_FP64 | NSM_FP_MASKED | NSM_IOPL_OK |
                NSM_X87_NARROW | NSM_X87_WIDE;
#endif
            const u8 block_cpl = static_cast<u8>((nb->key.mode >> 3) & 3u);
            const bool block_vm86 = (nb->key.mode & 4u) != 0;
            if (hp0 == hp1 && block_cpl == 3 && !block_vm86 &&
                !(nb->required_mask & volatile_req) &&
                native_host_dispatch_prepare_user_bank()) {
                void *dispatch_payload = nb->entry;
#if defined(PC_CI_NATIVE_CCALL_PROFILE) && \
    defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                profile_host_publish_attempted = profile_aperture_resolver;
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
                __atomic_store_n(&nb->host_dispatch_owner_cell.owner, target,
                                 __ATOMIC_RELEASE);
#endif
                if (void *base = host_dispatch_publish(
                        bus_ptr,
                        native_host_dispatch_active_bank,
                        segd[SEG_CS].base + regs.EIP,
                        nb->key.physical_start, dispatch_payload,
                        native_host_dispatch_fallback,
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                        target->host_dispatch_validation_landing,
#else
                        nullptr,
#endif
                        target->byte_span, &target->page_version[0],
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                        &target->host_dispatch_rearm,
#else
                        nullptr,
#endif
                        nullptr, 0
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                        , &target->host_dispatch_validations
#else
                        , nullptr
#endif
                        )) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE) && \
    defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                    profile_host_publish_succeeded = profile_aperture_resolver;
#endif
                    native_host_dispatch_context_aperture = base;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                    native_mask_refresh();
#else
                    native_host_dispatch_aperture = static_cast<u8 *>(base) +
                        static_cast<u64>(native_host_dispatch_active_bank) *
                            NATIVE_HOST_DISPATCH_BANK_BYTES;
#endif
                    st->host_dispatch_fills++;
                } else {
                    st->host_dispatch_excluded++;
                }
            } else {
                st->host_dispatch_excluded++;
            }
            }
        }
#endif
#if defined(PC_CI_NATIVE_CCALL_PROFILE) && \
    defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        if (profile_aperture_resolver) {
            const u32 pp0 = nb->key.physical_start >> 12;
            const u32 pp1 = (nb->key.physical_start + nb->key.byte_span - 1) >> 12;
            const u8 block_cpl = static_cast<u8>((nb->key.mode >> 3) & 3u);
            const bool block_vm86 = (nb->key.mode & 4u) != 0;
            u32 reason = 0;
            if (!native_host_dispatch_user_key_valid) {
                reason = 0;
            } else if (pp0 != pp1) {
                reason = 1;
            } else if ((block_cpl != 3 && !(native_host_dispatch_kernel_hot && block_cpl == 0)) ||
                       block_vm86) {
                reason = 2;
            } else {
                auto **slots = static_cast<void **>(native_host_dispatch_aperture);
                void *after = slots
                    ? __atomic_load_n(&slots[static_cast<u32>(segd[SEG_CS].base + regs.EIP)],
                                      __ATOMIC_ACQUIRE) : nullptr;
                reason = after == native_host_dispatch_fallback ? 3u
                    : after == nb->entry                        ? 4u : 5u;
            }
            st->ccall_aperture_publish[reason]++;
            if (reason == 3) {
                const u32 stage = !profile_host_publish_attempted ? 0u
                    : !profile_host_publish_succeeded             ? 1u : 2u;
                st->ccall_aperture_fallback_stage[stage]++;
            }
        }
#endif
        if (st->linkcache && code_page_version) {
            auto *lc = static_cast<typename J::link_cache_entry *>(native_link_cache);
            auto *set = &lc[((regs.EIP >> 2) & (st->lc_entries / st->lc_assoc - 1)) * st->lc_assoc];
            auto &le = (st->lc_assoc == 2 && set[1].eip == regs.EIP && set[0].eip != regs.EIP)
                           ? set[1]
                           : set[0];
            const bool demote = st->lc_assoc == 2 && &le == &set[0] && le.entry &&
                                le.eip != regs.EIP;
            const u32 lp0 = nb->key.physical_start >> 12;
            const u32 lp1 = (nb->key.physical_start + nb->key.byte_span - 1) >> 12;
            if (lp0 == lp1) {
                if (demote) set[1] = set[0];
#if defined(PC_CI_RUNTIME_PROFILES)
                if (!le.entry) st->lc_fills++;
                else if (le.eip != regs.EIP) st->lc_conflicts++;
                else {
                    st->lc_refreshes++;
#if defined(PC_CI_RUNTIME_PROFILES)
                    if (st->stats) [[unlikely]] {
                        if (le.mode_key != native_link_mode_key) st->lc_m_cs++;
                        else {
                            if (le.agen != fetch_a_link_epoch) st->lc_m_walk++;
                            else if (native_state_mask & le.req) st->lc_m_mask++;
                            else if (code_page_version[le.tphys] != le.vv) st->lc_m_version++;
                            else st->lc_m_ghost++;
                        }
                    }
#endif
                }
#endif
                le.entry = nullptr;
                le.eip = regs.EIP;
                le.mode_key = native_link_mode_key;
                le.tphys = lp0;
                le.req = nb->required_mask;
                le.vv = code_page_version[lp0];
                le.agen = fetch_a_link_epoch;
                le.entry = nb->entry;
            }
        }
        if (st->slowlink && st->slcache && code_page_version) {
            const u32 sp0 = nb->key.physical_start >> 12;
            const u32 sp1 = (nb->key.physical_start + nb->key.byte_span - 1) >> 12;
            if (sp0 == sp1) {
                auto *set = &st->slcache[J::slow_link_set(
                    regs.EIP, fetch_a_link_epoch, st->sl_entries, st->sl_assoc) * st->sl_assoc];
                u32 match = st->sl_assoc;
                for (u32 way = 0; way < st->sl_assoc; way++)
                    if (set[way].entry && set[way].eip == regs.EIP &&
                        set[way].mode_key == native_link_mode_key && set[way].agen == fetch_a_link_epoch) {
                        match = way;
                        break;
                    }
                if (match < st->sl_assoc) {
                    for (u32 way = match; way; way--) set[way] = set[way - 1];
#if defined(PC_CI_RUNTIME_PROFILES)
                    st->sl_refreshes++;
#endif
                } else {
#if defined(PC_CI_RUNTIME_PROFILES)
                    if (set[st->sl_assoc - 1].entry) st->sl_conflicts++;
                    else st->sl_fills++;
#endif
                    for (u32 way = st->sl_assoc - 1; way; way--)
                        set[way] = set[way - 1];
                }
                auto &se = set[0];
                se.entry = nullptr;
                se.eip = regs.EIP;
                se.mode_key = native_link_mode_key;
                se.tphys = sp0;
                se.req = nb->required_mask;
                se.vv = code_page_version[sp0];
                se.agen = fetch_a_link_epoch;
                se.entry = nb->entry;
            }
        }
        auto *pnb = source_nb ? source_nb
                              : static_cast<typename J::native_block *>(native_burst_prev);
        const u32 pnb_eip = source_nb ? source_eip : native_burst_prev_eip;
        if (
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
            !st->host_dispatch_only &&
#endif
            pnb && code_page_version && (pnb_eip >> 12) == (regs.EIP >> 12)) {
            const u32 p0 = nb->key.physical_start >> 12;
            const u32 p1 = (nb->key.physical_start + nb->key.byte_span - 1) >> 12;
            if (p0 == p1
                && pnb->owner_vp == &code_page_version[p0]
                ) {
                if (pnb->edge_agen != fetch_a_link_epoch) {
                    pnb->edge_entry[0] = nullptr;
                    pnb->edge_entry[1] = nullptr;
                    pnb->edge_agen = fetch_a_link_epoch;
                }
                for (u32 i = 0; i < 2; i++) {
                    if (pnb->edge_entry[i]) {
                        if (pnb->edge_eip[i] == regs.EIP) {
                            if (source_nb) {
                                pnb->edge_entry[i] = nullptr;
                                pnb->edge_req[i] = nb->required_mask;
                                pnb->edge_vv[i] = code_page_version[p0];
                                pnb->edge_tgt[i] = nb;
                                pnb->edge_entry[i] = nb->entry;
#if defined(PC_CI_RUNTIME_PROFILES)
                                st->edge_refreshes++;
#endif
                            }
                            break;
                        }
                        continue;
                    }
                    pnb->edge_eip[i] = regs.EIP;
                    pnb->edge_req[i] = nb->required_mask;
                    pnb->edge_vv[i] = code_page_version[p0];
                    pnb->edge_tgt[i] = nb;
                    pnb->edge_entry[i] = nb->entry;
#if defined(PC_CI_RUNTIME_PROFILES)
                    st->edge_fills++;
#endif
                    break;
                }
            }
        }
#if defined(PC_CI_RUNTIME_PROFILES)
        if (st->stats && pnb) {
            const bool same_page = (pnb_eip >> 12) == (regs.EIP >> 12);
            const bool capacity = same_page && pnb->edge_entry[0] && pnb->edge_entry[1] &&
                                  pnb->edge_eip[0] != regs.EIP && pnb->edge_eip[1] != regs.EIP;
            const u32 k = capacity ? static_cast<u32>(J::TK_CAPACITY) : J::terminal_kind(*pnb);
            st->tc_kind[k]++;
            if (!same_page) st->tc_xpage[k]++;
        }
#endif
#if defined(PC_CI_RUNTIME_PROFILES) && defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        if (st->stats && pnb) {
            u32 kind = 6;
            if (native_host_dispatch_user_key_valid) {
                const void *b = census_slot_before;
                kind = b == nb->entry                                    ? 0u
                    : b == native_host_dispatch_fallback                 ? 1u
                    : b && b == target->host_dispatch_guarded_landing    ? 2u
                    : b && b == target->host_dispatch_validation_landing ? 3u
                    : b && b == target->host_dispatch_ci_landing         ? 4u : 5u;
                if (kind == 2) {
                    const bool stable_ok = (native_state_mask &
                        (nb->required_mask & ~J::host_dispatch_volatile_mask)) == 0;
                    st->rs_guard_why[!stable_ok ? 0 : !cached_block_fetch_proven(*target) ? 1
                        : (target->no_host_mmu && !nb->checked_memory)                ? 2 : 3]++;
                }
                const void *after = __atomic_load_n(&static_cast<void **>(
                    native_host_dispatch_aperture)[segd[SEG_CS].base + regs.EIP], __ATOMIC_ACQUIRE);
                if (after == nb->entry) st->rs_after_raw++;
            }
            st->rs_slot[kind]++;
            if (kind == 6) {
                const u8 key_mode = cached_block_mode();
                auto &k = st->rs_slow_key[native_host_dispatch_stable_key(native_mask_compute()) ^
                                          (u64{key_mode} << 56)];
                k[0]++; k[1] = key_mode;
            }
            auto &e = st->rs_eip[segd[SEG_CS].base + regs.EIP];
            e[0]++; e[1] = kind; e[2] = nb->required_mask;
        }
#endif
        native_burst_prev = nb;
        native_burst_prev_eip = cached_block_start_eip;
        st->entries_native++;
        return reinterpret_cast<u64>(nb->entry);
    }
}
