template<variants V>
bool core<V>::native_region_supported(const decoded_region &region) const {
#if X86_JIT_HAVE_NATIVE
    using J = x86_native_jit<V>;
    if (region.graph.entry_failure != region::stop::none || region.graph.blocks.empty() ||
        region.graph.nodes.empty() || region.instructions.size() != region.graph.nodes.size())
        return false;
    const bool protected_notes = (cached_block_mode() & 6) == 2;
    const bool notes = x87_note_publication == X87::core::NOTE_NONE || protected_notes;
    const bool x87_enabled = fpu.mode == 2 && notes;
#if defined(__aarch64__) || defined(EMUSYNE_X64_PARA)
    constexpr bool fault_site_meta = true;
#else
    constexpr bool fault_site_meta = false;
#endif
#if X86_JIT_X64_PIN
    if (const auto *st = static_cast<const typename J::state *>(native_state);
        st && st->para_enabled && st->para_regions) {
        const u8 mode = cached_block_mode();
        const bool user = (mode & 0x9fu) == 0x1bu;
        bool pinned_kernel = (mode & 0x1fu) == 0x03u && native_cs_pinned_hot() && st->para_regions_pinned;
        if (pinned_kernel) {
            const u64 pin = native_cs_limit_pin;
            for (const auto &n : region.graph.nodes) {
                pinned_kernel &= u64(n.insn.pc) + n.insn.length - 1 <= pin && n.insn.target <= pin;
                for (u32 e = 0; e < n.successor_count && e < 2; ++e)
                    pinned_kernel &= n.successors[e].pc <= pin;
            }
        }
        if ((!user && !pinned_kernel) || segd[SEG_CS].base) {
            diag_region_unsupported = (mode & 0x1fu) == 0x03u && native_cs_pinned_hot() && st->para_regions_pinned ? 2 : 1;
            return false;
        }
        const bool cells_ok = J::para_region_cells(static_cast<u32>(region.instructions.size()),
            [&](u32 n) -> const typename J::cell_t & { return region.instructions[n].cell; });
        if (!cells_ok) diag_region_unsupported = 3; // TEMP diag: an unlowerable cell
        return cells_ok;
    }
#endif
    return J::supported_cfg_cells(static_cast<u32>(region.instructions.size()),
        [&](u32 n) -> const typename J::cell_t & { return region.instructions[n].cell; },
        cached_block_mode(), fault_site_meta, x87_enabled, true, region_supervisor_memory) != 0;
#else
    return false;
#endif
}

template<variants V>
std::vector<u32> core<V>::native_region_wait_heads(const decoded_region &region, bool chains,
                                                  std::vector<region_wait_loop> *loops) {
#if X86_JIT_HAVE_NATIVE
    if (!wait_loops_idle) return {};
    u32 physical = 0;
    if (chains && (region.graph.blocks.empty() ||
                   !probe_translate_fetch(segd[SEG_CS].base + region.graph.blocks.front().pc, physical)))
        chains = false;
    return x86_native_jit<V>::region_wait_heads(region, chains ? this : nullptr, physical & ~0xfffu,
                                                cached_block_mode(), loops);
#else
    return {};
#endif
}

template<variants V>
std::vector<typename core<V>::region_wait_loop> core<V>::native_region_wait_laps(
    decoded_region &region, const std::vector<region_wait_loop> &loops, bool mark) {
#if X86_JIT_HAVE_NATIVE
    return x86_native_jit<V>::region_wait_laps(region.graph, loops, mark);
#else
    return {};
#endif
}

template<variants V>
bool core<V>::native_para_regions() const {
#if X86_JIT_HAVE_NATIVE && X86_JIT_X64_PIN
    using J = x86_native_jit<V>;
    const auto *st = static_cast<const typename J::state *>(native_state);
    const u8 mode = cached_block_mode();
    return st && st->para_enabled && st->para_regions && !segd[SEG_CS].base &&
        ((mode & 0x9fu) == 0x1bu ||
         ((mode & 0x1fu) == 0x03u && native_cs_pinned_hot() && st->para_regions_pinned));
#else
    return false;
#endif
}

template<variants V>
bool core<V>::native_region_admits_cell(const decoded_cell &cell) const {
#if X86_JIT_HAVE_NATIVE && X86_JIT_X64_PIN
    using J = x86_native_jit<V>;
    if (native_para_regions())
        return J::para_region_cells(1, [&](u32) -> const typename J::cell_t & { return cell; });
#else
#endif
    return true;
}

template<variants V>
void core<V>::native_detach(decoded_block &block) {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        block.native = nullptr;
        block.native_family = nullptr;
        block.native_live = false;
        block.native_attach_attempted = false;
        block.ci_hot_qualified = false;
    }
}

template<variants V>
void core<V>::native_attach(decoded_block &block) {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (!st) return;
        native_restart_catalog();
        block.native_attach_attempted = true;
        const bool deferred_fetch = [&] {
            if (block.region_data()) {
                for (u32 n = 0; n < block.instruction_count; ++n)
                    if (block.instruction(n).exec == &core::cached_deferred_fetch) return true;
                return false;
            }
            return block.instruction_count &&
                block.instruction(block.instruction_count - 1).exec == &core::cached_deferred_fetch;
        }();
        if (deferred_fetch && (block.region_data() || !st->tiered_compilation)) {
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
            native_publish_dispatch(block);
#endif
            return;
        }
#if defined(EMUSYNE_X64_PARA)
        const bool para_real = st->para_enabled && st->para_real_mode && !(block.mode & 0b010u);
        const bool para_seg =
            st->para_enabled && st->para_segmented && (block.mode & 0b110u) == 0b010u;
        if (!para_real && !para_seg &&
            ((block.mode & 0b111u) != 0b011u || segd[SEG_CS].base != 0)) {
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
            native_publish_dispatch(block);
#endif
            return;
        }
#endif
        if (st->cache.size() >= J::state::CAP) {
            fprintf(stderr,
                    "[x86-native] CAP flush: %zu logical identities (policy bug — investigate)\n",
                    st->cache.size());
#if defined(PC_CI_RUNTIME_PROFILES)
            st->flushes++;
#endif
            if (native_executing) {
                native_cap_reset_pending = true;
                block.native_attach_attempted = false;
                return;
            }
            native_reset();
            block.native_attach_attempted = true;
        }
        const logical_block_key key = logical_key_of(block);
        auto &slot = st->cache[key];
        if (slot && slot->compiled_linear != block.start_linear) {
#if defined(PC_CI_RUNTIME_PROFILES)
            st->mirror_va++;
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
            native_publish_dispatch(block);
#endif
            return;
        }
        if (!slot) {
            slot = std::make_unique<typename J::native_family>();
            slot->key = key;
            slot->compiled_linear = block.start_linear;
            slot->deferred_tail = deferred_fetch;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            slot->memory_tier = st->diagnostics.checked_writes ? 1 : 0;
            slot->checked_write_all = st->diagnostics.checked_writes;
#endif
            for (u32 cell = 0; cell < block.cells.size(); ++cell) {
                if (!block.instruction_slot(cell)) continue;
                if (block.cells[cell].prefix_cycles & decoded_cell_checked_memory) {
                    J::set_checked_write_cell(slot->checked_memory_cells, cell);
                    slot->memory_tier = 1;
                }
                if (block.cells[cell].prefix_cycles & decoded_cell_checked_write) {
                    J::set_checked_write_cell(slot->checked_write_cells, cell);
                    slot->memory_tier = 1;
                }
            }
#if defined(PC_CI_RUNTIME_PROFILES)
            if (st->compile_report) {
                const bool new_physical =
                    st->compile_report_seen_physical.insert(key.physical_start).second;
                u64 ph = key.code_hash ^ (static_cast<u64>(key.physical_start) << 32) ^
                         (static_cast<u64>(key.physical_start) * 0x9E3779B97F4A7C15ull);
                ph ^= ph >> 29;
                const bool new_content = st->compile_report_seen_phys_hash.insert(ph).second;
                if (st->gameplay_compile_base_valid) {
                    if (new_physical) st->gameplay_new_physical++;
                    else if (new_content) st->gameplay_new_content++;
                    else st->gameplay_new_shape++;
                }
            }
#endif
            if (st->x87inline && fpu.mode == 2)
                for (u32 n = 0; n < block.instruction_count; n++)
                    if (J::x87_inline_kind(block.instruction(n))) {
                        slot->precision_variants = true;
                        break;
                    }
#if defined(PC_CI_RUNTIME_PROFILES)
            st->attaches++;
        } else {
            st->reattaches++;
#endif
        }
        block.native_family = slot.get();
        for (u32 cell = 0; cell < block.cells.size(); ++cell) {
            if (!block.instruction_slot(cell) ||
                !(block.cells[cell].prefix_cycles & decoded_cell_checked_memory) ||
                J::checked_write_cell(slot->checked_memory_cells, cell)) continue;
            native_promote_checked_site(native_rebind_precision(block, false), cell, true);
        }
        J::apply_ci_checked_write_policy(this, block, *slot);
        if (slot->memory_tier >= 2) {
            mark_ci_checked_memory(block);
            set_ci_checked_policy(block, true);
        }
        void *const old_native = block.native;
        const bool old_native_live = block.native_live;
        native_rebind_precision(block, false);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
        if (old_native_live == block.native_live &&
            (!block.native_live || old_native == block.native))
            native_publish_dispatch(block);
#endif
    }
}

template<variants V>
void *core<V>::native_rebind_precision(decoded_block &block, bool hot_start) {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        auto *family = static_cast<typename J::native_family *>(block.native_family);
        if (!family || !st) return nullptr;
        void *const old_native = block.native;
        const bool old_native_live = block.native_live;
        const u8 pc = static_cast<u8>((fpu.cw >> 8) & 3);
        // Reserved PC=01: the undefined architectural case.
        const u8 variant = J::select_precision_variant(
            st, family, pc, fpu.native_wide_mask != 0);
        const u8 memory_tier = family->memory_tier;
        auto &slot = family->artifact[variant][memory_tier];
        if (!slot) {
            if (!block.region_data() && memory_tier != 1)
                slot = J::catalog_take(st, family->key, family->compiled_linear, variant, memory_tier);
            if (!slot) {
                slot = std::make_unique<typename J::native_block>();
                slot->optimization_level = st->tiered_compilation ? 0 : J::default_mir_optimization_level;
                slot->catalog_compiled_linear = family->compiled_linear;
                slot->key = family->key;
                slot->owner_vp = &code_page_version[family->key.physical_start >> 12];
                slot->fp_variant = variant;
                J::apply_checked_write_policy(*slot, *family);
            }
            slot->family = family;
            if (hot_start)
                slot->hotness.store(native_threshold - 1, std::memory_order_relaxed);
        }
        block.native = slot->state == 1 ? slot.get() : nullptr;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
        __atomic_store_n(&slot->host_dispatch_owner_cell.owner, &block,
                         __ATOMIC_RELEASE);
#endif
        block.native_live = block.native != nullptr;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
        if (old_native_live != block.native_live ||
            (block.native_live && old_native != block.native))
            native_publish_dispatch(block);
#endif
        return slot.get();
    }
    return nullptr;
}

template<variants V>
void core<V>::native_refresh_ci_callable(decoded_block &block) {
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        const auto context = static_cast<MIR_context_t>(native_host_dispatch_landing_context);
        if (!context) return;
        if (block.host_dispatch_ci_landing)
            J::update_dispatch_ci_callable(context, block.host_dispatch_ci_landing,
                select_ci_block_entry<true, false>(block));
        if (block.host_dispatch_guarded_landing)
            J::update_dispatch_ci_callable(context, block.host_dispatch_guarded_landing,
                select_ci_block_entry<true, true>(block));
    }
#endif
}

template<variants V>
void core<V>::native_restore_fpu_demoted() {
    auto demoted = std::move(native_fpu_demoted);
    native_fpu_demoted.clear();
    for (auto *block : demoted)
        if (block->valid) native_publish_dispatch(*block);
}

template<variants V>
void core<V>::native_publish_dispatch(decoded_block &block) {
#if defined(PC_CHURN_CENSUS)
    churn.publish_dispatch++;
#endif
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        if (!block.valid || block.cells.empty()) return;
        if (pending_persistent_block == &block) return;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
        if (block.native_live && block.native) {
            auto *live_nb = static_cast<typename J::native_block *>(block.native);
            __atomic_store_n(&live_nb->host_dispatch_owner_cell.owner, &block,
                             __ATOMIC_RELEASE);
        }
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
        if (!host_dispatch_publish || !native_host_dispatch_context_aperture) return;
        const u8 block_cpl = static_cast<u8>((block.mode >> 3) & 3u);
        const bool publish_cpl = block_cpl == 3
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            || (native_host_dispatch_kernel_hot && block_cpl == 0)
#endif
            ;
        const bool real_mode_block = !(block.mode & 2u);
        const bool segmented_block = !real_mode_block && !segd[SEG_CS].flat && !native_cs_pinned_hot();
        if (!publish_cpl || (block.mode & 4u) != 0 ||
            (real_mode_block && !(block.native_live && block.native)) ||
            (segmented_block &&
             !(native_host_dispatch_segmented_hot && block.native_live && block.native)) ||
            (segd[SEG_CS].base != 0 && !real_mode_block && !segmented_block)) {
            if (code_write_census) [[unlikely]]
                note_publish_refusal(!publish_cpl ? 0 : (block.mode & 4u) ? 1 : 2);
            return;
        }
        if (block.mode != cached_block_mode() ||
            (!physical_block_cache_enabled && block.mapping_epoch != mapping_epoch)) {
            if (code_write_census) [[unlikely]] note_publish_refusal(3);
            return;
        }
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        if (__atomic_load_n(&block.host_dispatch_rearm, __ATOMIC_ACQUIRE)) {
            if (code_write_census) [[unlikely]] note_publish_refusal(4);
            return;
        }
#endif
        if (!code_page_version) return;
        for (u32 n = 0; n < block.page_count; n++)
            if (code_page_version[block.source_page(n)] != block.source_version(n)) {
                if (code_write_census) [[unlikely]] note_publish_refusal(5);
                return;
            }

        const u32 source_pages = ((block.start_linear & 0xfffu) + block.byte_span + 4095u) >> 12;
        // Paging off has no Accessed bits.
        const bool fetch_a_proven =
            cached_block_fetch_proven(block) || (native_real_mode_raw && real_mode_block);
        u32 current_physical = 0;
        if (!block.byte_span || (!block.region_data() && source_pages != block.page_count) ||
            !block.dispatch_source_count()) {
            if (code_write_census) [[unlikely]] note_publish_refusal(6);
            return;
        }
        if (!probe_translate_fetch(block.start_linear, current_physical) ||
            current_physical != block.physical_start) {
            if (code_write_census) [[unlikely]] note_publish_refusal(7);
            return;
        }
        host_dispatch_source_span inline_source{};
        std::vector<host_dispatch_source_span> overflow_sources;
        const u32 source_count = block.dispatch_source_count() - 1;
        const u32 primary_bytes = block.dispatch_primary_bytes();
        const host_dispatch_source_span *sources = &inline_source;
        if (source_count == 1) inline_source = block.dispatch_source(1);
        else if (source_count > 1) {
            overflow_sources.reserve(source_count);
            for (u32 n = 1; n <= source_count; ++n)
                overflow_sources.push_back(block.dispatch_source(n));
            sources = overflow_sources.data();
        }

        auto *st = static_cast<typename J::state *>(native_state);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        auto landing_context =
            static_cast<MIR_context_t>(native_host_dispatch_landing_context);
        if (!landing_context) return;
#else
        if (!st || !st->host_dispatch) return;
#endif

        if (!native_host_dispatch_fallback) return;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        if (block_cpl == 0 && !native_host_dispatch_user_key_valid && !block.native_live) return;
        if (!native_host_dispatch_prepare_user_bank()) {
            if (code_write_census && segmented_block) [[unlikely]] note_publish_refusal(8);
            return;
        }
        qualify_ci_hot_policy(block);
        if (!block.host_dispatch_validation_landing || block.page_count > 2) {
            block.host_dispatch_validation_landing = J::make_dispatch_validation_landing(
                landing_context, this, &block,
                &core::cached_block_validate_prefix_entry);
            if (!block.host_dispatch_validation_landing) return;
        }
        const auto ci_entry = select_ci_block_entry<true, false>(block);
        if (!block.host_dispatch_ci_landing) {
            block.host_dispatch_ci_landing = J::make_dispatch_ci_landing(
                landing_context, this, &block, ci_entry);
            if (!block.host_dispatch_ci_landing) return;
        } else
            J::update_dispatch_ci_callable(
                landing_context, block.host_dispatch_ci_landing, ci_entry);
#else
        if (block.native_live) {
            if (!native_host_dispatch_prepare_user_bank()) return;
        } else if (!native_host_dispatch_aperture ||
                   !native_host_dispatch_user_key_valid) {
            return;
        }
#endif
        void *jit_target =
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            block.host_dispatch_ci_landing;
#else
            native_host_dispatch_fallback;
#endif
        auto *nb = static_cast<typename J::native_block *>(block.native);
        bool raw_eligible = false;
        if (st && block.native_live && nb && nb->state == 1 && nb->entry
#if !defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            && (native_state_mask & nb->required_mask) == 0
#endif
            ) {
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            const bool stable_state_ok =
                (native_state_mask &
                 (nb->required_mask & ~J::host_dispatch_volatile_mask)) == 0;
#else
            constexpr bool stable_state_ok = true;
#endif
            u64 volatile_req = 0;
#if !defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            volatile_req |=
                NSM_FPU_OK | NSM_FP32 | NSM_FP64 | NSM_FP_MASKED | NSM_IOPL_OK |
                NSM_X87_NARROW | NSM_X87_WIDE;
#endif
            const bool raw_demote = block.no_host_mmu && !nb->checked_memory;
            raw_eligible = stable_state_ok && fetch_a_proven && !raw_demote &&
                           !(nb->required_mask & volatile_req);
            if (raw_eligible) {
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
                __atomic_store_n(&nb->host_dispatch_owner_cell.owner, &block,
                                 __ATOMIC_RELEASE);
#endif
                jit_target = nb->entry;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                // The FPU unavailable: CR0.TS, set by a lazy-FPU kernel at every thread switch
                // until the thread's first FPU instruction.
                auto *copied = nb->upgrade_from;
                if ((native_state_mask & nb->required_mask & NSM_FPU_OK) && copied &&
                    copied->copied_baseline && copied->state == 1 && copied->entry &&
                    !(native_state_mask & copied->baseline_required_mask) &&
                    native_fpu_demoted.size() < 4096) {
                    __atomic_store_n(&copied->host_dispatch_owner_cell.owner, &block, __ATOMIC_RELEASE);
                    jit_target = copied->entry;
                    if (std::find(native_fpu_demoted.begin(), native_fpu_demoted.end(), &block) ==
                        native_fpu_demoted.end())
                        native_fpu_demoted.push_back(&block);
                    st->fpu_demotions++;
                }
#endif
            }
        }
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        if (fetch_a_proven && st && block.native_live && !raw_eligible) {
            const auto guarded_ci_entry = select_ci_block_entry<true, true>(block);
            if (!block.host_dispatch_guarded_landing) {
                block.host_dispatch_guarded_landing = J::make_dispatch_landing(
                    landing_context, this, &block, guarded_ci_entry);
            } else
                J::update_dispatch_ci_callable(
                    landing_context, block.host_dispatch_guarded_landing,
                    guarded_ci_entry);
            if (!block.host_dispatch_guarded_landing) return;
            jit_target = block.host_dispatch_guarded_landing;
        }
#endif
#if X86_JIT_X64_PIN
        if (raw_eligible && block.host_dispatch_guarded_landing)
            J::retarget_dispatch_entries(block, jit_target, native_host_dispatch_active_bank,
                                         block.host_dispatch_guarded_landing);
#endif
        if (void *base = host_dispatch_publish(
                bus_ptr,
                native_host_dispatch_active_bank,
                block.start_linear,
                block.physical_start, jit_target, native_host_dispatch_fallback,
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                block.host_dispatch_validation_landing,
#else
                nullptr,
#endif
                primary_bytes, &block.page_version[0],
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                &block.host_dispatch_rearm,
#else
                nullptr,
#endif
                sources, source_count
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                , &block.host_dispatch_validations
#else
                , nullptr
#endif
                )) {
            native_host_dispatch_context_aperture = base;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            native_mask_refresh();
#else
            native_host_dispatch_aperture = static_cast<u8 *>(base) +
                static_cast<u64>(native_host_dispatch_active_bank) *
                    NATIVE_HOST_DISPATCH_BANK_BYTES;
#endif
            if (st) st->host_dispatch_ci_owner_fills++;
        }
#else
#endif
    } else {
    }
}

template<variants V>
bool core<V>::native_artifact_cell_is_string(void *artifact, u32 ci_cell) const {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        const auto *nb = static_cast<const typename J::native_block *>(artifact);
        if (!nb) return false;
        for (u32 k = 0; k < nb->icount && k < nb->cells.size(); ++k)
            if (nb->ci_cell(k) == ci_cell)
                return string_opcode(nb->cells[k].opcode);
    }
    return false;
}

#if defined(PC_CI_ONE_WINDOW)
template<variants V>
bool core<V>::native_artifact_cell_writes(void *artifact, u32 ci_cell, u32 linear) const {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        const auto *nb = static_cast<const typename J::native_block *>(artifact);
        if (!nb) return false;
        for (u32 k = 0; k < nb->icount && k < nb->cells.size(); ++k)
            if (nb->ci_cell(k) == ci_cell)
                return cell_writes_at(nb->cells[k], linear);
    }
    return false;
}
#endif

template<variants V>
void core<V>::native_promote_checked_write(void *artifact, u32 cell) {
    native_promote_checked_site(artifact, cell, false);
}

template<variants V>
void core<V>::native_promote_checked_memory_site(decoded_block &block, u32 cell) {
    promote_ci_checked_memory(block, cell);
    if (block.native_family) {
        void *artifact = native_rebind_precision(block, false);
        native_promote_checked_site(artifact, cell, true);
        native_rebind_precision(block, true);
    }
    native_publish_dispatch(block);
}

template<variants V>
bool core<V>::host_mmu_device_promote(u64 host_pc, u64 &resume_pc) {
#if defined(EMUSYNE_X64_PARA)
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        auto *old = static_cast<typename J::native_block *>(native_fault_artifact);
        auto *const owner = static_cast<decoded_block *>(native_fault_ci_owner);
        const u32 cell = native_fault_ci_cell;
        if (!st || !st->para_device || !native_executing || !old || !old->para_body ||
            old->state != 1 || !old->family || !owner || !owner->valid ||
            owner->native_family != old->family || owner->native != old || cell == UINT32_MAX)
            return false;
        auto *family = old->family;
        if (family->memory_tier >= 2 || J::checked_write_cell(family->checked_memory_cells, cell))
            return false;
        const auto hit = J::find_fault_marker(st, static_cast<uintptr_t>(host_pc));
        if (hit.block != old || !hit.marker || hit.marker->site >= old->fault_sites.size())
            return false;
        const auto &site = old->fault_sites[hit.marker->site];
        if (site.kind != J::FSK_RAW_ACCESS || site.cell != cell) return false;
        const size_t offset = hit.marker->code_offset;

        auto next = J::snapshot_upgrade(st, *old);
        next->upgrade_from = nullptr;
        next->optimization_level = old->optimization_level;
        J::set_checked_write_cell(next->checked_memory_cells, cell);
        bool compiled;
        {
            const host_work_scope work(*this);
            const u32 mxcsr = __builtin_ia32_stmxcsr();
            __builtin_ia32_ldmxcsr(native_c_mxcsr);
            st->para_cs_limit_pin = native_cs_limit_pin;
            compiled = J::try_compile_para(st->ctx, st, next.get(), 0);
            __builtin_ia32_ldmxcsr(mxcsr);
        }
        const auto *code = static_cast<const u8 *>(next->machine_code);
        bool same = compiled && code && offset + 5 < next->machine_code_len && code[offset] == 0xE9;
        if (same) {
            same = false;
            for (const auto &marker : next->fault_markers)
                if (marker.code_offset == offset + 5 && marker.site < next->fault_sites.size() &&
                    next->fault_sites[marker.site].cell == cell)
                    same = true;
        }
        if (!same) {
            st->para_device_promote_rejects++;
            return false;
        }

        native_promote_checked_site(old, cell, true);
        if (family->memory_tier != 1) return false;
        auto &slot = family->artifact[old->fp_variant][1];
        if (slot) family->retired_artifacts.push_back(std::move(slot));
        slot = std::move(next);
        auto *nb = slot.get();
        nb->hotness.store(native_threshold - 1, std::memory_order_relaxed);
        __atomic_store_n(&nb->host_dispatch_owner_cell.owner, owner, __ATOMIC_RELEASE);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        if (!J::try_bind_dispatch_body(st, nb, owner)) return false;
#endif
        if (!J::publish_fault_sites(st, nb)) return false;
        nb->entry = nb->async_entry;
        nb->state = 1;
        native_rebind_precision(*owner, false);
        if (owner->native != nb) return false;
        native_publish_dispatch(*owner);
        resume_pc = reinterpret_cast<u64>(code) + offset;
        st->para_device_promotions++;
        return true;
    }
#endif
    return false;
}

template<variants V>
void core<V>::native_renote_wait_link(decoded_block &link, renote_role role) {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
#if X86_JIT_HAVE_NATIVE
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        auto *family = static_cast<typename J::native_family *>(link.native_family);
        if (!st || !family) return;
        bool stale = false;
        for (u32 fp = 0; fp < J::FPV_COUNT; fp++)
            for (u32 tier = 0; tier < 3; tier++)
                if (const auto *old = family->artifact[fp][tier].get();
                    old && (role == renote_cycle_partner ? !old->wait_cycle_delta
                            : old->wait_chain_role != (role == renote_chain_close ? 2 : 1)))
                    stale = true;
        if (!stale) return;
        for (u32 fp = 0; fp < J::FPV_COUNT; fp++)
            for (u32 tier = 0; tier < 3; tier++) {
                auto &old = family->artifact[fp][tier];
                if (!old) continue;
                if (old->async_state.load(std::memory_order_acquire) != 1) old->required_mask = ~0ull;
                family->retired_artifacts.push_back(std::move(old));
            }
        family->retire_continuations();
#if defined(PC_CI_NATIVE_HOST_DISPATCH) && !X86_JIT_X64_PIN
        if (st->host_dispatch && host_dispatch_invalidate)
            host_dispatch_invalidate(bus_ptr, family->key.physical_start >> 12);
#endif
        J::for_each_decoded_owner(*this, *family, [this, family](decoded_block &decoded) {
#if X86_JIT_X64_PIN
            if (!J::retire_dispatch_owner(this, decoded) && host_dispatch_invalidate)
                host_dispatch_invalidate(bus_ptr, family->key.physical_start >> 12);
#else
#endif
        });
        st->wait_chain_renotes++;
        if (J::wait_chain_report())
            fprintf(stderr, "[x86-wait-chain] %s %08x compiles again with its role\n",
                    role == renote_cycle_partner ? "cycle partner" : role == renote_chain_close ? "close" : "link",
                    link.start_linear);
#else
#endif
    }
}

template<variants V>
void core<V>::native_promote_site(void *artifact, u32 cell, promoted_site kind) {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        auto *faulting = static_cast<typename J::native_block *>(artifact);
        auto *family = faulting ? faulting->family : nullptr;
        const bool reads = kind == promoted_site::memory, sse = kind == promoted_site::sse_exact;
        const bool demote = kind == promoted_site::raw;
        if (!st || !family || (!sse && family->memory_tier >= 2) ||
            (kind == promoted_site::write && !faulting->has_ci_cell(cell))) return;
        u8 new_tier = sse ? family->memory_tier : 1;
        if (demote) {
            if (family->memory_tier != 1 || family->checked_write_all) return;
            const bool memory = J::clear_checked_write_cell(family->checked_memory_cells, cell);
            const bool write = J::clear_checked_write_cell(family->checked_write_cells, cell);
            if (!memory && !write) return;
            if (family->demotion_strikes.size() <= cell) family->demotion_strikes.resize(cell + 1);
            family->demotion_strikes[cell]++;
            if (!J::any_checked_cell(family->checked_memory_cells) &&
                !J::any_checked_cell(family->checked_write_cells)) {
                family->checked_memory_cells.clear();
                family->checked_write_cells.clear();
                new_tier = 0;
            }
        } else {
            auto &sites = reads ? family->checked_memory_cells
                        : sse           ? family->sse_exact_cells : family->checked_write_cells;
            if (J::checked_write_cell(sites, cell)) return;
            J::set_checked_write_cell(sites, cell);
            if (!sse && cell < family->demotion_strikes.size() && family->demotion_strikes[cell])
                st->checked_repromotions++;
        }
        family->retire_continuations();
#if defined(PC_CI_NATIVE_HOST_DISPATCH) && !X86_JIT_X64_PIN
        if (st->host_dispatch && host_dispatch_invalidate)
            host_dispatch_invalidate(bus_ptr, family->key.physical_start >> 12);
#endif

        const u8 old_tier = family->memory_tier;
        const u8 fault_variant = faulting->fp_variant;
        typename J::native_block *old_artifact[J::FPV_COUNT]{};
        void *old_entry[J::FPV_COUNT]{};
        for (u32 fp = 0; fp < J::FPV_COUNT; fp++) {
            old_artifact[fp] = family->artifact[fp][old_tier].get();
            if (!old_artifact[fp]) continue;
            old_entry[fp] = old_artifact[fp]->entry;
            if (old_artifact[fp]->async_state.load(std::memory_order_acquire) != 1)
                old_artifact[fp]->required_mask = ~0ull;
        }
        family->memory_tier = new_tier;

        if (!sse) J::for_each_decoded_owner(*this, *family, [this, family, cell, reads, demote](decoded_block &decoded) {
            if (decoded.instruction_slot(cell)) {
                if (demote) demote_ci_checked(decoded, cell);
                else if (reads) promote_ci_checked_memory(decoded, cell);
                else promote_ci_checked_write(decoded, cell);
#if X86_JIT_X64_PIN
#if defined(PC_CHURN_CENSUS)
                churn.promote_retire++;
#endif
                if (!J::retire_dispatch_owner(this, decoded) && host_dispatch_invalidate)
                    host_dispatch_invalidate(bus_ptr, family->key.physical_start >> 12);
#endif
            }
        });

        const auto retire_tier = [&](u8 tier) {
            for (u32 fp = 0; fp < J::FPV_COUNT; fp++)
                if (family->artifact[fp][tier])
                    family->retired_artifacts.push_back(std::move(family->artifact[fp][tier]));
        };
        if (old_tier == new_tier || demote) retire_tier(old_tier);
        if (demote && new_tier != old_tier) retire_tier(new_tier);

        auto &checked = family->artifact[fault_variant][new_tier];
        if (!checked) {
            checked = std::make_unique<typename J::native_block>();
            checked->optimization_level = st->tiered_compilation ? 0 : J::default_mir_optimization_level;
            checked->catalog_compiled_linear = family->compiled_linear;
            checked->key = family->key;
            checked->family = family;
            checked->owner_vp = &code_page_version[family->key.physical_start >> 12];
            checked->fp_variant = fault_variant;
            J::apply_checked_write_policy(*checked, *family);
            checked->hotness.store(native_threshold - 1, std::memory_order_relaxed);
        }

#if !defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        const auto old_block = [&](const typename J::native_block *candidate) {
            for (const auto *old : old_artifact)
                if (old && candidate == old) return true;
            return false;
        };
#endif
        const auto old_code = [&](const void *entry) {
            if (!entry) return false;
            for (const void *old : old_entry)
                if (old && entry == old) return true;
            return false;
        };

#if !defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        for (auto &family_slot : st->cache) {
            auto *source_family = family_slot.second.get();
            if (!source_family) continue;
            for (auto &precision_slots : source_family->artifact)
                for (auto &artifact_slot : precision_slots) {
                    auto *source = artifact_slot.get();
                    if (!source) continue;
                    for (u32 edge = 0; edge < 2; edge++)
                        if (old_block(source->edge_tgt[edge]) ||
                            old_code(source->edge_entry[edge])) {
                            source->edge_entry[edge] = nullptr;
                            source->edge_tgt[edge] = nullptr;
                        }
                    if (old_code(source->redge_entry)) source->redge_entry = nullptr;
                }
        }
#else
#endif
        if (st->lcache)
            for (u32 n = 0; n < st->lc_entries; n++)
                if (old_code(st->lcache[n].entry)) st->lcache[n].entry = nullptr;
        if (st->slcache)
            for (u32 n = 0; n < st->sl_entries; n++)
                if (old_code(st->slcache[n].entry)) st->slcache[n].entry = nullptr;

        auto &promotions = demote ? st->checked_demotions
                         : reads               ? st->checked_memory_promotions
                         : sse                 ? st->sse_exact_promotions : st->raw_write_promotions;
        promotions++;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (st->stats && promotions <= 16) {
            size_t selected_sites = 0;
            for (u64 word : reads ? family->checked_memory_cells
                          : sse         ? family->sse_exact_cells : family->checked_write_cells)
                selected_sites += std::popcount(word);
            if (demote)
                for (u64 word : family->checked_memory_cells) selected_sites += std::popcount(word);
            fprintf(stderr,
                    "[x86-native] %s promotion #%llu phys=%08x hash=%016llx "
                    "fpv=%u cell=%u sites=%zu\n",
                    demote ? "raw (demotion)" : reads ? "checked-memory-site" : sse                         ? "sse-exact" : "checked-write",
                    static_cast<unsigned long long>(promotions),
                    family->key.physical_start,
                    static_cast<unsigned long long>(family->key.code_hash),
                    fault_variant, cell, selected_sites);
        }
#endif
    } else {
    }
}

template<variants V>
void core<V>::native_queue_checked_demotion(u64 host_pc) {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        native_fault_site_info owner{};
        if (!st || !native_fault_site_lookup(host_pc, owner) || owner.cell == UINT16_MAX) return;
        auto *artifact = static_cast<typename J::native_block *>(owner.artifact);
        auto *family = artifact ? artifact->family : nullptr;
        const u32 cell = owner.cell;
        if (!family || family->memory_tier != 1 || family->checked_write_all ||
            (cell < family->demotion_strikes.size() &&
             family->demotion_strikes[cell] >= J::checked_demotion_strikes) ||
            (!J::checked_write_cell(family->checked_memory_cells, cell) &&
             !J::checked_write_cell(family->checked_write_cells, cell)) ||
            !J::checked_cell_runs_done(st, *artifact, cell)) return;
        st->checked_demotion_queue.emplace_back(artifact, cell);
    } else {
    }
}

template<variants V>
void core<V>::native_drain_checked_demotions() {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (!st || st->checked_demotion_queue.empty()) return;
        auto queue = std::move(st->checked_demotion_queue);
        st->checked_demotion_queue.clear();
        for (const auto &[artifact, cell] : queue) native_promote_site(artifact, cell, promoted_site::raw);
    }
}

template<variants V>
void core<V>::native_note_sse_cold_exit(void *artifact, u32 cell) {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *nb = static_cast<typename J::native_block *>(artifact);
        if (auto *st = static_cast<typename J::state *>(native_state)) st->sse_cold_exits++;
        if (!nb || !nb->family) return;
        constexpr u32 promote_after = 32;
        if (++nb->family->sse_cold_exits[cell] == promote_after)
            native_promote_site(artifact, cell, promoted_site::sse_exact);
    } else {
    }
}

template<variants V>
void core<V>::native_promote_checked_memory(void *artifact) {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        auto *faulting = static_cast<typename J::native_block *>(artifact);
        auto *family = faulting ? faulting->family : nullptr;
        if (!st || !family || family->memory_tier >= 2) return;
#if defined(PC_CI_NATIVE_HOST_DISPATCH) && !X86_JIT_X64_PIN
        if (st->host_dispatch && host_dispatch_invalidate)
            host_dispatch_invalidate(bus_ptr, family->key.physical_start >> 12);
#endif

#if !defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        typename J::native_block *old_block_list[J::FPV_COUNT * 2]{};
#endif
        void *old_entry[J::FPV_COUNT * 2]{};
        u32 old_count = 0;
        for (u32 fp = 0; fp < J::FPV_COUNT; fp++) {
            for (u32 tier = 0; tier < 2; tier++) {
                auto *old = family->artifact[fp][tier].get();
                if (!old) continue;
#if !defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                old_block_list[old_count] = old;
#endif
                old_entry[old_count] = old->entry;
                old_count++;
                old->required_mask = ~0ull;
            }
        }
        family->memory_tier = 2;
        family->retire_continuations();

        J::for_each_decoded_owner(*this, *family, [this, family](decoded_block &decoded) {
            mark_ci_checked_memory(decoded);
            set_ci_checked_policy(decoded, true);
#if X86_JIT_X64_PIN
#if defined(PC_CHURN_CENSUS)
            churn.promote_retire++;
#endif
            if (!J::retire_dispatch_owner(this, decoded) && host_dispatch_invalidate)
                host_dispatch_invalidate(bus_ptr, family->key.physical_start >> 12);
#endif
        });

        auto &checked = family->artifact[faulting->fp_variant][2];
        if (!checked) {
            checked = std::make_unique<typename J::native_block>();
            checked->optimization_level = st->tiered_compilation ? 0 : J::default_mir_optimization_level;
            checked->catalog_compiled_linear = family->compiled_linear;
            checked->key = family->key;
            checked->family = family;
            checked->owner_vp = &code_page_version[family->key.physical_start >> 12];
            checked->fp_variant = faulting->fp_variant;
            checked->checked_write = true;
            checked->checked_memory = true;
            checked->hotness.store(native_threshold - 1, std::memory_order_relaxed);
        }

#if !defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        const auto old_block = [&](const typename J::native_block *candidate) {
            for (u32 n = 0; n < old_count; n++)
                if (candidate == old_block_list[n]) return true;
            return false;
        };
#endif
        const auto old_code = [&](const void *entry) {
            if (!entry) return false;
            for (u32 n = 0; n < old_count; n++)
                if (entry == old_entry[n]) return true;
            return false;
        };

#if !defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        for (auto &family_slot : st->cache) {
            auto *source_family = family_slot.second.get();
            if (!source_family) continue;
            for (auto &precision_slots : source_family->artifact)
                for (auto &artifact_slot : precision_slots) {
                    auto *source = artifact_slot.get();
                    if (!source) continue;
                    for (u32 edge = 0; edge < 2; edge++)
                        if (old_block(source->edge_tgt[edge]) ||
                            old_code(source->edge_entry[edge])) {
                            source->edge_entry[edge] = nullptr;
                            source->edge_tgt[edge] = nullptr;
                        }
                    if (old_code(source->redge_entry)) source->redge_entry = nullptr;
                }
        }
#else
#endif
        if (st->lcache)
            for (u32 n = 0; n < st->lc_entries; n++)
                if (old_code(st->lcache[n].entry)) st->lcache[n].entry = nullptr;
        if (st->slcache)
            for (u32 n = 0; n < st->sl_entries; n++)
                if (old_code(st->slcache[n].entry)) st->slcache[n].entry = nullptr;

        st->checked_memory_promotions++;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (st->stats && st->checked_memory_promotions <= 16)
            fprintf(stderr,
                    "[x86-native] checked-memory promotion #%llu phys=%08x hash=%016llx "
                    "fpv=%u old-tier=%u\n",
                    static_cast<unsigned long long>(st->checked_memory_promotions),
                    family->key.physical_start,
                    static_cast<unsigned long long>(family->key.code_hash),
                    faulting->fp_variant, faulting->checked_write ? 1u : 0u);
#endif
    } else {
    }
}

template<variants V>
bool core<V>::native_try_install_baseline(decoded_block &block, void *artifact, u32 heat) {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        auto *base = static_cast<typename J::native_block *>(artifact);
#if defined(__aarch64__) && defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (st && st->diagnostics.replay.enabled) return false;
        if (st && st->diagnostics.denies(segd[SEG_CS].base + regs.EIP,
                                         block.physical_start, block.code_hash))
            return false;
#endif
        if (!st || !base || !st->tiered_compilation || heat < st->baseline_threshold ||
            base->baseline_attempted || base->state != 0 ||
            base->async_state.load(std::memory_order_relaxed) != 0 ||
            base->machine_code)
            return false;

        auto *family = base->family;
        const u8 memory = base->checked_memory ? 2 : base->checked_write ? 1 : 0;
        if (!family || family->memory_tier != memory ||
            family->artifact[base->fp_variant][memory].get() != base)
            return false;

        base->baseline_attempted = true;
        std::unique_ptr<typename J::native_block> candidate(
            static_cast<typename J::native_block *>(native_build_copied(block, base, heat)));
        if (!candidate) return false;
        auto &slot = family->artifact[candidate->fp_variant][memory];
        if (slot.get() != base) {
            family->retired_artifacts.push_back(std::move(candidate));
            return false;
        }
        slot = std::move(candidate);
        auto *installed = slot.get();
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        static const u32 describe_eip = [] {
            const char *text = getenv("PC_DESCRIBE_COPIED_EIP");
            return text && *text ? static_cast<u32>(strtoul(text, nullptr, 16)) : 0u;
        }();
        if (describe_eip) {
            u32 pc = installed->dbg_eip;
            bool holds = false;
            for (u32 n = 0; n < installed->icount && !holds; ++n) {
                const u32 at = installed->region
                    ? installed->dbg_eip + installed->region->sites[n].guest_offset : pc;
                holds = at == describe_eip;
                pc += installed->cells[n].length;
            }
            if (holds) J::describe_native(installed, cfg_diagnostic::stage::compiled);
        }
#endif
        block.native = installed;
        block.native_live = true;
        st->baseline_compiles++;
        st->adopted++;
        if (!installed->upgrade_trigger) J::request_upgrade(st, installed);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
        native_publish_dispatch(block);
#endif
        return true;
#else
        return false;
#endif
    }
    return false;
}

template<variants V>
void *core<V>::native_build_copied(decoded_block &block, void *like_artifact, u32 heat,
                                   u32 checked_write_cell) {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
#if defined(__aarch64__) && defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        auto *like = static_cast<typename J::native_block *>(like_artifact);
        auto *family = like ? like->family : nullptr;
        if (!st || !family) return nullptr;
        const host_work_scope work(*this);
        // The generic timer is one register read.
        const auto counter = [] { return __builtin_arm_rsr64("cntvct_el0"); };
        const u64 attempt_start = counter();
        const auto finish_attempt = [&] {
            static const u64 frequency = __builtin_arm_rsr64("cntfrq_el0");
            st->baseline_attempts++;
            st->baseline_attempt_ns += frequency
                ? static_cast<u64>((static_cast<unsigned __int128>(counter() - attempt_start) *
                                    1'000'000'000u) / frequency)
                : 0;
        };
        if (!native_prepare_compiler_layout()) {
            finish_attempt();
            return nullptr;
        }

        auto candidate = std::make_unique<typename J::native_block>();
        candidate->key = like->key;
        candidate->family = family;
        candidate->fp_variant = like->fp_variant;
        candidate->optimization_level = 0;
        candidate->baseline_attempted = true;
        candidate->hotness.store(heat, std::memory_order_relaxed);
        if (st->upgrade_ring && heat < UINT32_MAX - 1)
            candidate->upgrade_trigger = std::max<u32>(st->cold_floor, heat + 1);
        candidate->catalog_compiled_linear = like->catalog_compiled_linear;
        candidate->catalog_priority = like->catalog_priority;
        candidate->catalog_current_order = like->catalog_current_order;
        J::apply_checked_write_policy(*candidate, *family);
        if (checked_write_cell != UINT32_MAX)
            J::set_checked_write_cell(candidate->checked_write_cells, checked_write_cell);
        candidate->owner_vp = like->owner_vp;

        J::snapshot(st, candidate.get(), block, this);
        candidate->snap_mask = (~native_state_mask) & NSM_CAPABILITIES;
        candidate->cs_pin_limit = (candidate->snap_mask & NSM_CS_PIN_MASK) ? native_cs_limit_pin : 0;
        candidate->snap_x87mode = fpu.mode;
        candidate->dbg_eip = segd[SEG_CS].base + regs.EIP;
        candidate->rs_call = candidate->rs_ret = 0;
        candidate->rs_fallthrough = 0;
        if (st->retstack && candidate->icount) {
            const auto &terminal = candidate->cells[candidate->icount - 1];
            if (terminal.opcode == 0xC2 || terminal.opcode == 0xC3) {
                candidate->rs_ret = 1;
            } else if (terminal.opcode == 0xE8 ||
                       (terminal.opcode == 0xFF && ((terminal.modrm >> 3) & 7) == 2)) {
                const u32 fallthrough = regs.EIP + candidate->key.byte_span;
                if ((fallthrough >> 12) == (regs.EIP >> 12)) {
                    candidate->rs_call = 1;
                    candidate->rs_fallthrough = fallthrough;
                }
            }
        }
        candidate->wait_loop = J::wait_loop_shape(*candidate);
        J::note_wait_roles(this, block, *candidate);

        const auto erase_profile_snapshot = [&] {
#if defined(PC_CI_RUNTIME_PROFILES)
            if (st->profile_map && st->profile_map_code) {
                std::lock_guard<std::mutex> lock(st->profile_map_m);
                if (auto it = st->profile_guest_snapshots.find(candidate.get());
                    it != st->profile_guest_snapshots.end())
                    it->second.hash = 0;
            }
#endif
        };
        native_ci::sequence private_image;
        const bool reuse = !st->baseline_image_busy;
        auto &image = reuse ? st->baseline_image : private_image;
        if (reuse) {
            image.reset();
            st->baseline_image_busy = true;
        }
        struct release_workspace {
            bool *busy;
            ~release_workspace() { if (busy) *busy = false; }
        } release{reuse ? &st->baseline_image_busy : nullptr};
        std::string error;
        const bool baseline_built =
            J::build_baseline_register_image(*candidate, image, error, st);
        const u64 volatile_required =
            candidate->required_mask & J::host_dispatch_volatile_mask;
        if (!baseline_built || volatile_required) {
            erase_profile_snapshot();
            st->baseline_rejects++;
            st->baseline_last_error = baseline_built
                ? "Copied owner requires a volatile dispatch capability" : error;
            st->baseline_reject_reasons[st->baseline_last_error]++;
            finish_attempt();
            return nullptr;
        }
        if (!J::publish_baseline_image(st->ctx, st, 0, *candidate, block, image, error)) {
            st->baseline_publish_failures++;
            family->retired_artifacts.push_back(std::move(candidate));
            finish_attempt();
            return nullptr;
        }
#if defined(__aarch64__)
        asm volatile("isb" ::: "memory");
#endif
        candidate->entry = candidate->async_entry;
        candidate->state = 1;
        candidate->baseline_required_mask = candidate->required_mask;
        finish_attempt();
        return candidate.release();
#else
        return nullptr;
#endif
    }
    return nullptr;
}

template<variants V>
void core<V>::native_note_entry(decoded_block &block) {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        auto *nb = block.native_live
                       ? static_cast<typename J::native_block *>(block.native)
                       : static_cast<typename J::native_block *>(
                             native_rebind_precision(block, false));
        if (!nb) return;
        if (nb->state == 1 && (nb->required_mask & NSM_CS_PIN_MASK) &&
            (nb->required_mask & NSM_CS_PIN_MASK) != native_cs_pin_bit()) {
            nb->required_mask |= NSM_UNADOPTED;
            if (auto *family = static_cast<typename J::native_family *>(block.native_family)) {
                for (auto &precision : family->artifact)
                    for (auto &slot : precision)
                        if (slot.get() == nb) family->retired_artifacts.push_back(std::move(slot));
                J::for_each_decoded_owner(*this, *family, [&](decoded_block &owner) {
                    if (owner.native != nb) return;
                    owner.native = nullptr;
                    owner.native_live = false;
                    owner.native_attach_attempted = false;
                });
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
                if (host_dispatch_invalidate) host_dispatch_invalidate(bus_ptr, family->key.physical_start >> 12);
#endif
            }
            block.native = nullptr;
            block.native_live = false;
            block.native_attach_attempted = false;
            st->para_cs_pin_retired++;
            nb = static_cast<typename J::native_block *>(native_rebind_precision(block, false));
            if (!nb) return;
        }
        if (nb->state != 0) return;
#if X86_JIT_X64_PIN
        const bool para_first = st->para_enabled && !st->para_deferred;
        const bool para_pending = para_first && !nb->para_attempted;
#else
        constexpr bool para_first = false, para_pending = false;
#endif
        if (nb->fp_variant != J::FPV_ANY) {
            const u64 fp_req = J::x87_precision_req(st, nb->fp_variant);
            if (native_state_mask & (fp_req | NSM_FPU_OK)) {
                if (st->tiered_compilation &&
                    nb->async_state.load(std::memory_order_relaxed) == 0) {
                    u32 heat = nb->hotness.load(std::memory_order_relaxed);
                    if (heat != UINT32_MAX)
                        nb->hotness.store(++heat, std::memory_order_relaxed);
                    native_try_install_baseline(block, nb, heat);
                }
                return;
            }
        }
        const auto bump_hotness = [nb]() {
            u32 heat = nb->hotness.load(std::memory_order_relaxed);
            if (heat != UINT32_MAX) {
                heat++;
                nb->hotness.store(heat, std::memory_order_relaxed);
            }
            return heat;
        };
        u8 as = nb->async_state.load(std::memory_order_relaxed);
        if (as != 0) {
            if (as == 1) {
                bump_hotness();
                return;
            }
            as = nb->async_state.load(std::memory_order_acquire);
            if (as == 2) {
                const host_work_scope work(*this);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
                if (!st->compile_frame_replay.empty() &&
                    st->adopted.load(std::memory_order_relaxed) >=
                        st->replay_adopt_limit.load(std::memory_order_acquire))
                    return;
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
                const auto ta0 = st->compile_stage_report ? std::chrono::steady_clock::now()
                                                          : std::chrono::steady_clock::time_point{};
#endif
                if (block.no_host_mmu && !nb->checked_memory) {
                    nb->state = 2;
                    nb->async_state.store(0, std::memory_order_relaxed);
                    native_promote_checked_memory(nb);
                    native_rebind_precision(block, true);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
                    native_publish_dispatch(block);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
                    J::note_adopt_time(st, ta0);
#endif
                    return;
                }
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                if (!J::try_bind_dispatch_body(st, nb, &block)) return;
#endif
#if defined(__aarch64__)
                // The worker cleared the icache for the range it wrote, but this core's pipeline
                // may hold stale instructions speculatively fetched from it.
                asm volatile("isb" ::: "memory");
#endif
                if (!J::publish_fault_sites(st, nb)) {
                    fprintf(stderr, "[x86-native] rejecting artifact: fault-site map publication failed\n");
                    nb->state = 2;
                    block.native = nullptr;
                    block.native_live = false;
                    nb->async_state.store(0, std::memory_order_relaxed);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
                    native_publish_dispatch(block);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
                    J::note_adopt_time(st, ta0);
#endif
                    return;
                }
                nb->entry = nb->async_entry;
                nb->state = 1;
                block.native = nb;
                block.native_live = true;
                st->adopted++;
                J::request_upgrade(st, nb);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
                if (J::select_compile_diagnostic(st, nb, cfg_diagnostic::stage::installed))
                    J::describe_native(nb, cfg_diagnostic::stage::installed);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
                if (nb->compiled_once) st->q4_recompiles++;
                nb->compiled_once = 1;
                J::note_adopt_time(st, ta0);
#endif
            } else {
                nb->state = 2;
                block.native = nullptr;
                block.native_live = false;
            }
            nb->async_state.store(0, std::memory_order_relaxed);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
            native_publish_dispatch(block);
#endif
            return;
        }
        const u32 heat = bump_hotness();
        if (native_try_install_baseline(block, nb, heat)) return;
        if (nb->family && nb->family->deferred_tail) return;
        if (!para_first && heat < native_threshold) {
            if (st->spec && st->async && heat == st->cold_floor && nb->state == 0 &&
                nb->async_state.load(std::memory_order_relaxed) == 0 &&
                J::outstanding(st) < st->cold_limit) {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
                if (st->diagnostics.compile_limit || st->diagnostics.report_attempt_frames) {
                    const u64 slot = st->attempts.fetch_add(1, std::memory_order_relaxed);
                    if (st->diagnostics.compile_limit && slot >= st->diagnostics.compile_limit) {
                        st->attempts.fetch_sub(1, std::memory_order_relaxed);
                        return;
                    }
                }
#endif
                if (!native_prepare_compiler_layout()) return;

                J::snapshot(st, nb, block, this);
                nb->snap_mask = (~native_state_mask) & NSM_CAPABILITIES;
                nb->cs_pin_limit = (nb->snap_mask & NSM_CS_PIN_MASK) ? native_cs_limit_pin : 0;
                nb->snap_x87mode = fpu.mode;
                nb->dbg_eip = segd[SEG_CS].base + regs.EIP;
                nb->rs_call = nb->rs_ret = 0;
                nb->rs_fallthrough = 0;
                if (st->retstack && nb->icount) {
                    const auto &wt = nb->cells[nb->icount - 1];
                    if (wt.opcode == 0xC2 || wt.opcode == 0xC3) nb->rs_ret = 1;
                    else if (wt.opcode == 0xE8 ||
                             (wt.opcode == 0xFF && ((wt.modrm >> 3) & 7) == 2)) {
                        const u32 wf = regs.EIP + nb->key.byte_span;
                        if ((wf >> 12) == (regs.EIP >> 12)) {
                            nb->rs_call = 1;
                            nb->rs_fallthrough = wf;
                        }
                    }
                }
                nb->wait_loop = J::wait_loop_shape(*nb);
                J::note_wait_roles(this, block, *nb);
#if defined(PC_CI_RUNTIME_PROFILES)
                nb->enqueue_hotness = heat;
#endif
                if (J::enqueue(st, nb)) {
#if defined(PC_CI_RUNTIME_PROFILES)
                    st->cold_submitted++;
#endif
                }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
                else if (st->diagnostics.compile_limit || st->diagnostics.report_attempt_frames)
                    st->attempts.fetch_sub(1, std::memory_order_relaxed);
#endif
            }
            return;
        }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (st->diagnostics.denies(segd[SEG_CS].base + regs.EIP,
                                   block.physical_start, block.code_hash)) {
            nb->hotness.store(0, std::memory_order_relaxed);
            return;
        }
#endif
        if (!para_pending && st->async && J::outstanding(st) >= J::state::ASYNC_CAP) {
#if defined(PC_CI_RUNTIME_PROFILES)
            st->hot_pre_snapshot_full.fetch_add(1, std::memory_order_relaxed);
#endif
            nb->hotness.store(native_threshold - 1, std::memory_order_relaxed);
            return;
        }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (st->diagnostics.compile_limit || st->diagnostics.report_attempt_frames) {
            const u64 slot = st->attempts.fetch_add(1, std::memory_order_relaxed);
            if (st->diagnostics.compile_limit && slot >= st->diagnostics.compile_limit) {
                st->attempts.fetch_sub(1, std::memory_order_relaxed);
                return;
            }
            if (st->diagnostics.compile_limit && slot + 1 == st->diagnostics.compile_limit) {
                fprintf(stderr,
                        "[x86-native-max] final admitted compile #%llu: eip=%08x phys=%08x "
                        "icount=%u span=%u hash=%016llx\n",
                        static_cast<unsigned long long>(slot + 1),
                        segd[SEG_CS].base + regs.EIP, nb->key.physical_start,
                        nb->key.instruction_count, nb->key.byte_span,
                        static_cast<unsigned long long>(nb->key.code_hash));
                fprintf(stderr, "[x86-native-max] code context:");
                for (i32 off = -0x40; off < 0xC0; off++) {
                    if (!(off & 15))
                        fprintf(stderr, "\n  %08x: ", nb->key.physical_start + off);
                    if (const u8 *byte = ram_at(nb->key.physical_start + off, 1))
                        fprintf(stderr, "%02x ", *byte);
                    else
                        fputs("?? ", stderr);
                }
                fputc('\n', stderr);
            }
        }
#endif
        if (!native_prepare_compiler_layout()) return;

        J::snapshot(st, nb, block, this);
        nb->snap_mask = (~native_state_mask) & NSM_CAPABILITIES;
        nb->cs_pin_limit = (nb->snap_mask & NSM_CS_PIN_MASK) ? native_cs_limit_pin : 0;
        nb->snap_x87mode = fpu.mode;
        nb->dbg_eip = segd[SEG_CS].base + regs.EIP;
        nb->rs_call = nb->rs_ret = 0;
        nb->rs_fallthrough = 0;
        if (st->retstack && nb->icount) {
            const auto &rs_term = nb->cells[nb->icount - 1];
            const u8 rs_op = rs_term.opcode;
            if (rs_op == 0xC2 || rs_op == 0xC3) {
                nb->rs_ret = 1;
            } else if (rs_op == 0xE8 || (rs_op == 0xFF && ((rs_term.modrm >> 3) & 7) == 2)) {
                const u32 ft = regs.EIP + nb->key.byte_span;
                if ((ft >> 12) == (regs.EIP >> 12)) {
                    nb->rs_call = 1;
                    nb->rs_fallthrough = ft;
                }
            }
        }
        nb->wait_loop = J::wait_loop_shape(*nb);
        J::note_wait_roles(this, block, *nb);
#if defined(PC_CI_RUNTIME_PROFILES)
        nb->enqueue_hotness = heat;
#endif
        const host_work_scope work(*this);
#if defined(EMUSYNE_X64_PARA)
        st->para_cs_limit_pin = native_cs_limit_pin;
#endif
        if (para_first && st->para_report) {
            auto &shapes = st->para_cs_shapes;
            auto it = std::find_if(shapes.begin(), shapes.end(), [&](const auto &s) {
                return s.sel == regs.CS && s.base == segd[SEG_CS].base && s.limit == segd[SEG_CS].limit && s.mode == block.mode; });
            if (it == shapes.end()) shapes.push_back({regs.CS, segd[SEG_CS].base, segd[SEG_CS].limit, block.mode, 1});
            else it->compiles++;
        }
        const bool para_compiled = para_first && J::try_compile_para(st->ctx, st, nb, 0);
        if (!para_compiled && para_first && st->para_only) {
            nb->state = 2;
            nb->cells = {};
            block.native = nullptr;
            block.native_live = false;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
            if (block.region_data()) {
                para_region_refused.insert(persistent_block_key(block.physical_start, block.start_linear,
                    block.mode, physical_block_cache_enabled ? 0u : block.mapping_epoch));
                supersede_refused_region();
                para_region_superseded = &block;
                ++para_region_fallbacks;
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
                if (host_dispatch_invalidate) host_dispatch_invalidate(bus_ptr, block.physical_start >> 12);
#endif
                return;
            }
            native_publish_dispatch(block);
#endif
            return;
        }
        if (!para_compiled && st->async) {
            if (!J::enqueue(st, nb)) {
#if defined(PC_CI_RUNTIME_PROFILES)
                st->hot_late_enqueue_full.fetch_add(1, std::memory_order_relaxed);
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
                if (st->diagnostics.compile_limit || st->diagnostics.report_attempt_frames)
                    st->attempts.fetch_sub(1, std::memory_order_relaxed);
#endif
                nb->hotness.store(native_threshold - 1, std::memory_order_relaxed);
            }
            return;
        }
        if (!para_compiled && !J::supported_block(st, nb)) {
            nb->state = 2;
            nb->cells = {};
            block.native = nullptr;
            block.native_live = false;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
            native_publish_dispatch(block);
#endif
            return;
        }
        if (!para_compiled) J::compile_in(st->ctx, st, nb, 0);
#if defined(PC_CI_RUNTIME_PROFILES)
        const auto ta0 = st->compile_stage_report ? std::chrono::steady_clock::now()
                                                  : std::chrono::steady_clock::time_point{};
#endif
        if (!J::publish_fault_sites(st, nb)) {
            fprintf(stderr, "[x86-native] rejecting artifact: fault-site map publication failed\n");
            nb->state = 2;
            block.native = nullptr;
            block.native_live = false;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
            native_publish_dispatch(block);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
            J::note_adopt_time(st, ta0);
#endif
            return;
        }
        nb->entry = nb->async_entry;
        nb->state = 1;
        block.native = nb;
        block.native_live = true;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (J::select_compile_diagnostic(st, nb, cfg_diagnostic::stage::installed))
            J::describe_native(nb, cfg_diagnostic::stage::installed);
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
        native_publish_dispatch(block);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        J::note_adopt_time(st, ta0);
#endif
    }
}
