template<variants V>
u8 core<V>::cached_block_mode() const {
    const bool cs32 = traits::isa386 && segd[SEG_CS].db;
    const bool protected_mode = traits::isa286 && (regs.CR0 & 1);
    u8 mode = static_cast<u8>(cs32) | (static_cast<u8>(protected_mode) << 1);
    if (extended_mode_key_enabled && protected_mode) {
        const bool vm86 = traits::isa386 && regs.F.VM;
        mode |= static_cast<u8>(vm86) << 2;
        mode |= static_cast<u8>(cpl() & 3u) << 3;
        // IOPL gates only CPL > 0; V86 is CPL 3.
        if (cpl()) mode |= static_cast<u8>(regs.F.IOPL & 3u) << 5;
    }
    mode |= static_cast<u8>(segd[SEG_CS].limit != UINT32_MAX) << 7;
    return mode;
}

template<variants V>
u32 core<V>::cached_block_slot_hash(u32 physical, u8 mode) const {
    const u32 epoch_hash =
        physical_block_cache_enabled ? 0 : mapping_epoch * 0x9E3779B9u;
    return physical ^ epoch_hash ^
           (static_cast<u32>(mode & 1u) * 0x85EBCA6Bu) ^
           (static_cast<u32>((mode >> 1) & 1u) * 0xC2B2AE35u);
}

template<variants V>
[[gnu::noinline, gnu::cold]] void core<V>::note_cached_fetch_page_miss(
    u32 lin, u64 tag, fetch_a_cache_entry &cached) {
#if defined(PC_FETCH_A_PROFILE)
    fetch_a_misses++;
    if (cached.tag) fetch_a_collisions++;
#endif
    const u32 pde_a = backing_physical((regs.CR3 & 0xFFFFF000u) + ((lin >> 22) << 2));
    const u32 pde = peek_phys32(pde_a);
#if defined(PC_FETCH_A_PROFILE)
    fetch_a_pde_reads++;
#endif
    if (large_page(pde)) {
        if (!(pde & 1) || large_page_reserved(pde)) return;
        if (!(pde & 0x20)) {
            wr_fetch_accessed8(pde_a, static_cast<u8>(pde | 0x20));
#if defined(PC_FETCH_A_PROFILE)
            fetch_a_pde_writes++;
#endif
        }
        const u32 code_physical_page = backing_physical(large_page_base(lin, pde)) >> 12;
        if (host_mmu_track_page_table &&
            host_mmu_track_page_table(bus_ptr, pde_a, code_physical_page)) {
            cached.tag = tag;
#if defined(PC_FETCH_A_PROFILE)
            fetch_a_publishes++;
#endif
        } else {
            invalidate_fetch_a_cache();
#if defined(PC_FETCH_A_PROFILE)
            fetch_a_track_failures++;
#endif
        }
        return;
    }
    if (pde & 1) {
        if (!(pde & 0x20)) {
            wr_fetch_accessed8(pde_a, static_cast<u8>(pde | 0x20));
#if defined(PC_FETCH_A_PROFILE)
            fetch_a_pde_writes++;
#endif
        }
        const u32 pte_a =
            backing_physical((pde & 0xFFFFF000u) + (((lin >> 12) & 0x3FFu) << 2));
        const u32 pte = peek_phys32(pte_a);
#if defined(PC_FETCH_A_PROFILE)
        fetch_a_pte_reads++;
#endif
        if (pte & 1) {
            if (!(pte & 0x20)) {
                wr_fetch_accessed8(pte_a, static_cast<u8>(pte | 0x20));
#if defined(PC_FETCH_A_PROFILE)
                fetch_a_pte_writes++;
#endif
            }
            const u32 code_physical_page = backing_physical(pte & 0xfffff000u) >> 12;
            const bool directory_tracked = host_mmu_track_page_table &&
                host_mmu_track_page_table(bus_ptr, pde_a, code_physical_page);
            const bool table_tracked = directory_tracked &&
                host_mmu_track_page_table(bus_ptr, pte_a, code_physical_page);
            if (table_tracked) {
                cached.tag = tag;
#if defined(PC_FETCH_A_PROFILE)
                fetch_a_publishes++;
#endif
            } else {
                invalidate_fetch_a_cache();
#if defined(PC_FETCH_A_PROFILE)
                fetch_a_track_failures++;
#endif
            }
        }
    }
}

template<variants V>
bool core<V>::note_cached_block_entry(decoded_block &block) {
    bool fetch_was_missing = false;
    if (code_write_census) [[unlikely]] {
        const u32 c = coverage_class(block.mode);
        if (block.native_live) {
            coverage_native_c_entries[c]++;
            auto &hot = coverage_native_hot[block.start_linear];
            hot.entries++;
            hot.instructions += block.instruction_count;
            hot.mode = block.mode;
            hot.cs = regs.CS;
        }
        else {
            coverage_ci_blocks[c]++;
            coverage_ci_instructions[c] += block.instruction_count;
            auto &hot = coverage_ci_hot[block.start_linear];
            hot.entries++;
            hot.instructions += block.instruction_count;
            hot.mode = block.mode;
            hot.cs = regs.CS;
        }
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    note_cached_entry_profile(block);
#endif
    // Architectural instruction-fetch Accessed bit.
    if (traits::isa386 && (regs.CR0 & 0x80000000u)) {
        const auto note_fetch_page = [this, &block](u32 lin) {
            const u32 linear_page = lin >> 12;
            const u64 tag = (static_cast<u64>(fetch_a_generation) << 32) | linear_page;
            fetch_a_cache_entry &cached =
                fetch_a_cache[linear_page & (fetch_a_cache_size - 1)];
#if defined(PC_FETCH_A_PROFILE)
            fetch_a_entries++;
#endif
            if (cached.tag == tag) {
#if defined(PC_FETCH_A_PROFILE)
                fetch_a_hits++;
#endif
                return false;
            }
            note_cached_fetch_page_miss(lin, tag, cached);
            return true;
        };

        // A final straddling instruction: both pages are architectural instruction fetches.
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
        u32 fetch_linear;
        if (physical_block_cache_enabled) [[likely]] {
            fetch_linear = block.start_linear;
        } else {
            fetch_linear = segd[SEG_CS].base + regs.EIP;
        }
#else
        const u32 fetch_linear = segd[SEG_CS].base + regs.EIP;
#endif
        fetch_was_missing = note_fetch_page(fetch_linear);
        for (u32 source = 1; source < block.page_count; ++source)
            fetch_was_missing |= note_fetch_page(
                (fetch_linear & 0xFFFFF000u) + block.source_linear_page_offset(source));
    }
    if (native_state && block.native_family) native_note_entry(block);
    return fetch_was_missing;
}

#if defined(PC_FETCH_A_PROFILE)
template<variants V>
void core<V>::dump_fetch_a_profile() const {
    fprintf(stderr,
            "\n=== x86 instruction-fetch A convergence cache ===\n"
            "entries=%llu hits=%llu misses=%llu hit=%.2f%% occupied-slot-misses=%llu\n"
            "walk reads: PDE=%llu PTE=%llu writes: PDE=%llu PTE=%llu\n"
            "publishes=%llu track-failures=%llu invalidations=%llu\n",
            static_cast<unsigned long long>(fetch_a_entries),
            static_cast<unsigned long long>(fetch_a_hits),
            static_cast<unsigned long long>(fetch_a_misses),
            fetch_a_entries ? 100.0 * static_cast<f64>(fetch_a_hits) /
                                  static_cast<f64>(fetch_a_entries) : 0.0,
            static_cast<unsigned long long>(fetch_a_collisions),
            static_cast<unsigned long long>(fetch_a_pde_reads),
            static_cast<unsigned long long>(fetch_a_pte_reads),
            static_cast<unsigned long long>(fetch_a_pde_writes),
            static_cast<unsigned long long>(fetch_a_pte_writes),
            static_cast<unsigned long long>(fetch_a_publishes),
            static_cast<unsigned long long>(fetch_a_track_failures),
            static_cast<unsigned long long>(fetch_a_invalidations));
}
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
template<variants V>
void core<V>::close_block_onehit_interval(u64 now) {
    if (!block_onehit_open) return;
    block_onehit_open = false;
    if (now < block_onehit_started_at) {
        ++block_profile_clock_regressions;
        return;
    }
    const u64 charge = now - block_onehit_started_at;
    auto &logical = (*logical_block_profile)[block_onehit_key];
    block_profile_guest_cycles += charge;
    logical.guest_cycles += charge;
    if (logical.guest_visits == 1) block_profile_singleton_cycles += charge;
}

template<variants V>
void core<V>::enter_block_onehit_interval(decoded_block &block) {
    if (!rep_master_cycles) return;
    close_block_onehit_interval(*rep_master_cycles);
    const logical_block_key key = logical_key_of(block);
    auto &logical = (*logical_block_profile)[key];
    if (logical.guest_visits == 1) {
        --block_profile_singletons;
        block_profile_singleton_cycles -= logical.guest_cycles;
    }
    if (++logical.guest_visits == 1) ++block_profile_singletons;
    ++block_profile_guest_visits;
    block_onehit_key = key;
    block_onehit_started_at = *rep_master_cycles;
    block_onehit_open = true;
}

template<variants V>
block_onehit_guest_snapshot core<V>::block_onehit_snapshot() const {
    const u64 elapsed = block_profile_window_started &&
        block_profile_last_master >= block_profile_first_master
            ? block_profile_last_master - block_profile_first_master : 0;
    const u64 accounted = block_profile_guest_cycles + block_profile_idle_cycles;
    return {
        .block_visits = block_profile_guest_visits,
        .block_cycles = block_profile_guest_cycles,
        .singleton_identities = block_profile_singletons,
        .singleton_cycles = block_profile_singleton_cycles,
        .idle_cycles = block_profile_idle_cycles,
        .clock_regressions = block_profile_clock_regressions,
        .elapsed_guest_cycles = elapsed,
        .other_guest_cycles = elapsed >= accounted ? elapsed - accounted : 0,
        .profile_enabled = block_hotness_profile,
        .native_coverage_complete = native_state == nullptr,
        .open_block = block_onehit_open,
        .accounting_valid = block_hotness_profile && block_profile_window_started &&
                            !block_onehit_open && elapsed >= accounted &&
                            block_profile_clock_regressions == 0,
    };
}

template<variants V>
void core<V>::close_block_onehit_fault(u64 projected_master) {
    if (!block_hotness_profile) return;
    close_block_onehit_interval(projected_master);
    block_profile_last_master = std::max(block_profile_last_master, projected_master);
}

template<variants V>
void core<V>::dump_block_onehit_guest_cycles() const {
    const auto s = block_onehit_snapshot();
    fprintf(stderr,
            "[x86-onehit] enabled=%u pure-ci-complete=%u open=%u "
            "visits=%llu block-cycles=%llu one-hit-identities=%llu "
            "one-hit-cycles=%llu idle-cycles=%llu other-cycles=%llu "
            "elapsed-guest-cycles=%llu accounting-valid=%u clock-regressions=%llu\n",
            s.profile_enabled ? 1u : 0u, s.native_coverage_complete ? 1u : 0u,
            s.open_block ? 1u : 0u,
            static_cast<unsigned long long>(s.block_visits),
            static_cast<unsigned long long>(s.block_cycles),
            static_cast<unsigned long long>(s.singleton_identities),
            static_cast<unsigned long long>(s.singleton_cycles),
            static_cast<unsigned long long>(s.idle_cycles),
            static_cast<unsigned long long>(s.other_guest_cycles),
            static_cast<unsigned long long>(s.elapsed_guest_cycles),
            s.accounting_valid ? 1u : 0u,
            static_cast<unsigned long long>(s.clock_regressions));
}

template<variants V>
void core<V>::retire_cached_block_profile(const decoded_block &block) {
    if (!block_hotness_profile || !block.valid || !block.hotness) return;

    block_profile_lifetimes++;
    block_profile_entries += block.hotness;
    block_profile_instructions +=
        static_cast<u64>(block.hotness) * block.instruction_count;
    for (u32 n = 0; n < block_hotness_threshold_count; n++) {
        const u32 threshold = block_hotness_thresholds[n];
        if (block.hotness <= threshold) continue;
        const u64 future_entries = block.hotness - threshold;
        block_profile_hot_blocks[n]++;
        block_profile_future_entries[n] += future_entries;
        block_profile_future_instructions[n] +=
            future_entries * block.instruction_count;
    }
    const logical_block_key key = logical_key_of(block);
    logical_block_hotness &logical = (*logical_block_profile)[key];
    logical.lifetimes++;
    logical.entries += block.hotness;
    logical.instructions +=
        static_cast<u64>(block.hotness) * block.instruction_count;
}
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
template<variants V>
void core<V>::dump_block_hotness_profile() {
    if (!block_hotness_profile || block_hotness_profile_dumped) return;

    block_hotness_profile_dumped = true;
    for_each_retained_decoded(
        [this](decoded_block &block) { retire_cached_block_profile(block); });
    dump_block_onehit_guest_cycles();

    fprintf(stderr,
            "\n=== x86 cached-block hotness profile ===\n"
            "lifetimes=%llu entries=%llu estimated-instructions=%llu\n"
            "slot misses: empty=%llu physical-alias=%llu mapping-alias=%llu "
            "mode-alias=%llu code-change=%llu\n"
            "threshold  hot-blocks  future-entries  entry-cover  "
            "future-instructions  instruction-cover\n",
            static_cast<unsigned long long>(block_profile_lifetimes),
            static_cast<unsigned long long>(block_profile_entries),
            static_cast<unsigned long long>(block_profile_instructions),
            static_cast<unsigned long long>(block_profile_empty_slots),
            static_cast<unsigned long long>(block_profile_physical_aliases),
            static_cast<unsigned long long>(block_profile_mapping_aliases),
            static_cast<unsigned long long>(block_profile_mode_aliases),
            static_cast<unsigned long long>(block_profile_code_changes));
    for (u32 n = 0; n < block_hotness_threshold_count; n++) {
        const f64 entry_cover =
            block_profile_entries
                ? 100.0 * static_cast<f64>(block_profile_future_entries[n]) /
                      block_profile_entries
                : 0.0;
        const f64 instruction_cover =
            block_profile_instructions
                ? 100.0 * static_cast<f64>(block_profile_future_instructions[n]) /
                      block_profile_instructions
                : 0.0;
        fprintf(stderr, "%9u  %10llu  %14llu  %10.2f%%  %19llu  %16.2f%%\n",
                block_hotness_thresholds[n],
                static_cast<unsigned long long>(block_profile_hot_blocks[n]),
                static_cast<unsigned long long>(block_profile_future_entries[n]), entry_cover,
                static_cast<unsigned long long>(block_profile_future_instructions[n]),
                instruction_cover);
    }

    u64 logical_entries = 0;
    u64 logical_instructions = 0;
    u64 logical_lifetimes = 0;
    for (const auto &[key, block] : *logical_block_profile) {
        logical_lifetimes += block.lifetimes;
        logical_entries += block.entries;
        logical_instructions += block.instructions;
    }
    fprintf(stderr,
            "\nlogical identities=%zu lifetimes=%llu entries=%llu "
            "estimated-instructions=%llu\n"
            "threshold  hot-identities  future-entries  entry-cover  "
            "future-instructions  instruction-cover\n",
            logical_block_profile->size(),
            static_cast<unsigned long long>(logical_lifetimes),
            static_cast<unsigned long long>(logical_entries),
            static_cast<unsigned long long>(logical_instructions));
    for (u32 n = 0; n < block_hotness_threshold_count; n++) {
        const u32 threshold = block_hotness_thresholds[n];
        u64 hot_identities = 0;
        u64 future_entry_count = 0;
        u64 future_instruction_count = 0;
        for (const auto &[key, block] : *logical_block_profile) {
            if (block.entries <= threshold) continue;
            hot_identities++;
            const u64 remaining = block.entries - threshold;
            future_entry_count += remaining;
            future_instruction_count +=
                static_cast<u64>(
                    static_cast<long double>(block.instructions) * remaining /
                    block.entries);
        }
        const f64 entry_cover =
            logical_entries
                ? 100.0 * static_cast<f64>(future_entry_count) / logical_entries
                : 0.0;
        const f64 instruction_cover =
            logical_instructions
                ? 100.0 * static_cast<f64>(future_instruction_count) /
                      logical_instructions
                : 0.0;
        fprintf(stderr, "%9u  %14llu  %14llu  %10.2f%%  %19llu  %16.2f%%\n",
                threshold, static_cast<unsigned long long>(hot_identities),
                static_cast<unsigned long long>(future_entry_count), entry_cover,
                static_cast<unsigned long long>(future_instruction_count),
                instruction_cover);
    }
}
#endif



template<variants V>
void core<V>::begin_cached_block() {
    churn.begin_block++;
    const hash_memo_scope memo_scope(this);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
    supersede_refused_region();
#endif
    if (code_write_census) [[unlikely]] note_entry_census();
    active_cached_block = nullptr;
    pending_decode_block = nullptr;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
    discard_pending_persistent_block();
#endif
    executing_cell = nullptr;
    cached_cell_index = 0;
    cached_cell_offset = 0;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
    cached_chain_settled_cells = 0;
#endif
    cached_chain_settled_cycles = 0;
    native_burst_ci_cell = UINT32_MAX;
    native_dispatch_validation_owner = nullptr;
    cached_block_start_eip = regs.EIP;

    if (!persistent_front_cache)
        persistent_front_cache =
            std::make_unique<decoded_block *[]>(persistent_front_cache_size);
    if (!code_page_version) code_page_version = std::make_unique<u32[]>(1 << 20);
    if (!code_page_state) code_page_state = std::make_unique<u8[]>(1 << 20);
    if (!code_page_spans) code_page_spans = std::make_unique<u64[]>(1 << 20);
#if defined(PC_CODE_WRITE_PROFILE)
    if (!code_write_frame_stamp) code_write_frame_stamp = std::make_unique<u32[]>(1 << 20);
    if (!code_write_bump_frame_stamp)
        code_write_bump_frame_stamp = std::make_unique<u32[]>(1 << 20);
#endif

    const u32 linear = phys(SEG_CS, regs.EIP);
    u32 physical;
    if (!probe_translate_fetch(linear, physical)) return;
    const u8 mode = cached_block_mode();
    decoded_block *&front =
        persistent_front_cache[cached_block_slot_hash(physical, mode) &
                               (persistent_front_cache_size - 1)];
    const auto current_owner = [&](decoded_block *block) {
        if (!block || block->start_linear != linear) return false;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (block_current_profile) [[unlikely]] block_current_profile->calls[0]++;
#endif

        code_revalidate_path = 4;
        const auto current = cached_block_current(*block, physical, mode);
        if (current == cached_block_stale) return false;
        if (current == cached_block_hash_converged) native_publish_dispatch(*block);
        return true;
    };
#if defined(PC_CI_RUNTIME_PROFILES)
    if (ci_profile) [[unlikely]] {
        ci_profile->persistent_front_probes[0]++;
        if (!front) ci_profile->persistent_front_empty[0]++;
    }
#endif

    decoded_block *const rejected_front = front;
    if (current_owner(front)) {
#if defined(PC_CI_RUNTIME_PROFILES)
        if (ci_profile) [[unlikely]] ci_profile->persistent_front_hits[0]++;
#endif

        active_cached_block = front;
        return;
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    if (ci_profile && front) [[unlikely]] ci_profile->persistent_front_rejected[0]++;
#endif

    const u64 persistent_key = persistent_block_key(
        physical, linear, mode, physical_block_cache_enabled ? 0u : mapping_epoch);
    decoded_block *last_current = nullptr;
    if (auto live = persistent_current.find(persistent_key);
        live != persistent_current.end()) {
        last_current = live->second;
        if (last_current && last_current != rejected_front && current_owner(last_current)) {
#if defined(PC_CI_RUNTIME_PROFILES)
            if (ci_profile) [[unlikely]] ci_profile->persistent_current_hits[0]++;
#endif

            front = last_current;
            active_cached_block = last_current;
            return;
        }
    }
    auto [first, last] = persistent_index.equal_range(persistent_key);
    for (auto it = first; it != last; ++it) {
        decoded_block *candidate = it->second;
        if (candidate == last_current || candidate == rejected_front) continue;
        if (current_owner(candidate)) {
#if defined(PC_CI_RUNTIME_PROFILES)
            if (ci_profile) [[unlikely]] ci_profile->persistent_history_hits[0]++;
#endif

            persistent_current[persistent_key] = candidate;
            front = candidate;
            active_cached_block = candidate;
            return;
        }
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    if (block_hotness_profile) {
        if (first == last) block_profile_empty_slots++;
        else block_profile_code_changes++;
    }
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    if (ci_profile) [[unlikely]] {
        if (first == last) ci_profile->block_miss_empty++;
        else ci_profile->block_miss_code_change++;
    }
#endif

    decoded_block *selected = allocate_pending_persistent_block();
    decoded_block &block = *selected;
    block.cells.clear();
    block.ci_required_mask = 0;
    block.native = nullptr;
    block.native_family = nullptr;
    block.native_live = false;
    block.native_attach_attempted = false;
    block.link_next = nullptr;
    block.link_alt = nullptr;
    block.link_next_linear = 0;
    block.link_alt_linear = 0;
    block.link_next_physical = 0;
    block.link_alt_physical = 0;
    block.physical_start = physical;
    block.mapping_epoch = mapping_epoch;
    block.link_mapping_epoch = 0;
    block.code_hash = code_hashing::seed;
    block.page_count = 0;
    block.byte_span = 0;
    block.hotness = 0;
    block.mode = mode;
    block.direct_linkable = false;
    block.valid = false;
    block.no_host_mmu = false;
    pending_decode_block = &block;
}

template<variants V>
void core<V>::end_cached_block() {
    restore_ci_source_store_successor();
#if defined(PC_CI_RUNTIME_PROFILES)
    if (block_onehit_open && rep_master_cycles)
        close_block_onehit_interval(*rep_master_cycles);
#endif
    pending_decode_block = nullptr;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
    discard_pending_persistent_block();
#endif
    executing_cell = nullptr;
    active_cached_block = nullptr;
    cached_chain_active = false;
    cached_chain_guard_miss = false;
    cached_chain_master_cycles = nullptr;
    cached_chain_next_event = nullptr;
    cached_chain_host_mmu = false;
    cached_chain_force_checked = false;
    native_code_write_ci_resume_pending = false;
    native_memory_reflect_ci_resume_pending = false;
    native_code_write_ci_resume_exit_after_retry = false;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
    supersede_refused_region();
#endif
}

template<variants V>
typename core<V>::decoded_block *core<V>::link_cached_block(bool publish_dispatch) {
    churn.link_block++;
    const hash_memo_scope memo_scope(this);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
    supersede_refused_region();
#endif
    const u8 mode = cached_block_mode();
    const u32 linear = phys(SEG_CS, regs.EIP);
    decoded_block *source = active_cached_block;

    if (physical_block_cache_enabled && source &&
        source->direct_linkable &&
        source->link_mapping_epoch == mapping_epoch) {
        const auto linked_current = [&](decoded_block *block, u32 expected_physical) {
            if (!block) return false;
#if defined(PC_CI_RUNTIME_PROFILES)
            if (block_current_profile) [[unlikely]]
                block_current_profile->calls[publish_dispatch ? 2 : 1]++;
#endif

            code_revalidate_path = 1;
            const auto current = cached_block_current(*block, expected_physical, mode);
            if (current == cached_block_stale) return false;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
            if (publish_dispatch && current == cached_block_hash_converged)
                native_publish_dispatch(*block);
#endif
            return true;
        };
        if (source->link_next_linear == linear &&
            linked_current(source->link_next, source->link_next_physical))
            return source->link_next;
        if (source->link_alt_linear == linear &&
            linked_current(source->link_alt, source->link_alt_physical)) {
            decoded_block *target = source->link_alt;
            const u32 target_linear = source->link_alt_linear;
            const u32 target_physical = source->link_alt_physical;
            source->link_alt = source->link_next;
            source->link_alt_linear = source->link_next_linear;
            source->link_alt_physical = source->link_next_physical;
            source->link_next = target;
            source->link_next_linear = target_linear;
            source->link_next_physical = target_physical;
            return target;
        }
    }

    u32 physical;
    if (!probe_translate_fetch(linear, physical)) return nullptr;
    const auto current = [&](decoded_block *block) {
        if (!block) return false;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (block_current_profile) [[unlikely]]
            block_current_profile->calls[publish_dispatch ? 2 : 1]++;
#endif

        code_revalidate_path = 3;
        return cached_block_current(*block, physical, mode) != cached_block_stale;
    };
    const auto linked_current = [&](decoded_block *block) {
        if (!block) return false;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (block_current_profile) [[unlikely]]
            block_current_profile->calls[publish_dispatch ? 2 : 1]++;
#endif

        code_revalidate_path = 2;
        const auto result = cached_block_current(*block, physical, mode);
        if (result == cached_block_stale) return false;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
        if (publish_dispatch && result == cached_block_hash_converged)
            native_publish_dispatch(*block);
#endif
        return true;
    };

    if (source) {
        if (!physical_block_cache_enabled) {
            if (linked_current(source->link_next)) return source->link_next;
            if (linked_current(source->link_alt)) {
                decoded_block *target = source->link_alt;
                source->link_alt = source->link_next;
                source->link_next = target;
                return target;
            }
        } else if (source->link_mapping_epoch != mapping_epoch) {
            source->link_next = nullptr;
            source->link_alt = nullptr;
            source->link_next_linear = 0;
            source->link_alt_linear = 0;
            source->link_next_physical = 0;
            source->link_alt_physical = 0;
            source->link_mapping_epoch = mapping_epoch;
        }
    }

    decoded_block *target = nullptr;
    decoded_block *&front =
        persistent_front_cache[cached_block_slot_hash(physical, mode) &
                               (persistent_front_cache_size - 1)];
#if defined(PC_CI_RUNTIME_PROFILES)
    if (ci_profile) [[unlikely]] {
        ci_profile->persistent_front_probes[1]++;
        if (!front) ci_profile->persistent_front_empty[1]++;
    }
#endif

    decoded_block *const rejected_front = front;
    if (front && front->start_linear == linear && current(front)) {
#if defined(PC_CI_RUNTIME_PROFILES)
        if (ci_profile) [[unlikely]] ci_profile->persistent_front_hits[1]++;
#endif

        target = front;
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    else if (ci_profile && front) [[unlikely]] {
        ci_profile->persistent_front_rejected[1]++;
    }
#endif
    if (!target) {
        const u64 persistent_key = persistent_block_key(
            physical, linear, mode, physical_block_cache_enabled ? 0u : mapping_epoch);
        decoded_block *last_current = nullptr;
        if (auto live = persistent_current.find(persistent_key);
            live != persistent_current.end()) {
            last_current = live->second;
            if (last_current && last_current != rejected_front &&
                last_current->start_linear == linear && current(last_current))
                target = last_current;
#if defined(PC_CI_RUNTIME_PROFILES)
            if (target && ci_profile) [[unlikely]]
                ci_profile->persistent_current_hits[1]++;
#endif

        }
        if (!target) {
            auto [first, last] = persistent_index.equal_range(persistent_key);
            for (auto it = first; it != last; ++it)
                if (it->second != last_current &&
                    it->second != rejected_front &&
                    it->second->start_linear == linear &&
                    current(it->second)) {
                    target = it->second;
#if defined(PC_CI_RUNTIME_PROFILES)
                    if (ci_profile) [[unlikely]]
                        ci_profile->persistent_history_hits[1]++;
#endif

                    persistent_current[persistent_key] = target;
                    break;
                }
        }
        if (!target) return nullptr;
        front = target;
    }
    if (source) {
        if (source->link_next != target || source->link_next_linear != linear ||
            source->link_next_physical != physical) {
            source->link_alt = source->link_next;
            source->link_alt_linear = source->link_next_linear;
            source->link_alt_physical = source->link_next_physical;
            source->link_next = target;
            source->link_next_linear = linear;
            source->link_next_physical = physical;
        }
    }
    if (publish_dispatch) native_publish_dispatch(*target);
    return target;
}

template<variants V>
[[gnu::always_inline]] typename core<V>::decoded_block *
core<V>::follow_cached_direct_link() {
    decoded_block *source = active_cached_block;
    if (!physical_block_cache_enabled ||
        !source || !source->direct_linkable ||
        source->link_mapping_epoch != mapping_epoch)
        return nullptr;

    const u32 linear = phys(SEG_CS, regs.EIP);
    decoded_block *target;
    u32 expected_physical;
    if (source->link_next && source->link_next_linear == linear) {
        target = source->link_next;
        expected_physical = source->link_next_physical;
    } else if (source->link_alt && source->link_alt_linear == linear) {
        target = source->link_alt;
        expected_physical = source->link_alt_physical;
    } else {
        return nullptr;
    }

    if (!target->valid || target->physical_start != expected_physical ||
        target->mode != source->mode)
        return nullptr;
    for (u32 n = 0; n < target->page_count; n++)
        if (code_page_version[target->source_page(n)] != target->source_version(n))
            return nullptr;
    return target;
}


template<variants V>
void core<V>::discard_cached_block() {
    pending_decode_block = nullptr;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
    discard_pending_persistent_block();
#endif
    executing_cell = nullptr;
    active_cached_block = nullptr;
}

template<variants V>
typename core<V>::decoded_cell *core<V>::cached_cell() {
    if (active_cached_block) {
        if (const auto *graph = active_cached_block->region_data()) {
            const u32 pc = regs.EIP;
            for (u32 n = 0; n < graph->graph.nodes.size(); ++n) {
                if (graph->graph.nodes[n].insn.pc != pc) continue;
                cached_cell_index = graph->node_cells[n];
                cached_cell_offset = segd[SEG_CS].base + pc - active_cached_block->start_linear;
                return &active_cached_block->cells[cached_cell_index];
            }
            return nullptr;
        }
    }
    if (!active_cached_block ||
        cached_cell_index >= active_cached_block->instruction_count)
        return nullptr;
    decoded_cell &cell = active_cached_block->cells[cached_cell_index];
    const u32 offset = (active_cached_block->mode & 1u)
                           ? regs.EIP - cached_block_start_eip
                           : static_cast<u16>(regs.IP - static_cast<u16>(cached_block_start_eip));
    if (cached_cell_offset != offset) {
        active_cached_block = nullptr;
        return nullptr;
    }
    return &cell;
}

template<variants V>
[[gnu::noinline, gnu::cold]] u64
core<V>::cached_block_hash_slow(const decoded_block &block) const {
    churn.hash_calls++;
    churn.hash_bytes += block.byte_span;
    u64 hash = code_hashing::seed;
    block.visit_source_spans([&](u32, u32 physical, u32 span) {
        if (!span) return;
        if (const u8 *ram = ram_at(physical, span)) {
            hash = code_hashing::append(hash, ram, span);
            return;
        }
        for (u32 byte = 0; byte < span; ++byte) {
            const u32 address = physical + byte;
            const u8 *ram = ram_at(address, 1);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            const u8 value = ram ? *ram
                : native_lockstep && bus_ptr == this
                    ? native_lockstep->read8(native_lockstep->raw_bus_ptr, address)
                    : read8(bus_ptr, address);
#else
            const u8 value = ram ? *ram : read8(bus_ptr, address);
#endif
            hash = code_hashing::append_byte(hash, value);
        }
    });
    return hash;
}

template<variants V>
u64 core<V>::cached_block_hash(const decoded_block &block) const {
    u64 hash = code_hashing::seed;
    const u32 bytes = block.byte_span;
    if (!bytes) {
        return hash;
    }
    if (block.region_data()) return cached_block_hash_slow(block);

    const u32 page_room = 0x1000u - (block.physical_start & 0xFFFu);
    if (bytes > page_room) [[unlikely]] return cached_block_hash_slow(block);
    const u8 *ram = ram_at(block.physical_start, bytes);
    if (!ram) [[unlikely]] return cached_block_hash_slow(block);
    const bool memo = hash_memo_depth != 0;
    if (memo && hash_memo.valid && hash_memo.physical == block.physical_start &&
        hash_memo.bytes == bytes)
        return hash_memo.hash;
    churn.hash_calls++;
    churn.hash_bytes += bytes;
    hash = code_hashing::append(hash, ram, bytes);
    if (memo) hash_memo = {block.physical_start, bytes, hash, true};
    return hash;
}

template<variants V>
void core<V>::note_code_revalidate_census(u32 page, bool equal, const decoded_block &block) {
    auto &p = code_revalidate_pages[page];
    (equal ? p.equal : p.differ)++;
    auto &b = code_revalidate_blocks[&block];
    (equal ? b.equal : b.differ)++;
    b.linear = block.start_linear;
    b.physical = block.physical_start;
    b.bytes = block.byte_span;
    b.cells = static_cast<u32>(block.cells.size());
    b.path |= static_cast<u8>(1u << (code_revalidate_path & 7));
}

template<variants V>
[[gnu::noinline, gnu::cold]] typename core<V>::cached_block_current_result
core<V>::cached_block_revalidate_changed(decoded_block &block, u32 mismatched_pages) {
#if defined(PC_CI_RUNTIME_PROFILES)
    if (block_current_profile) [[unlikely]] {
        block_current_profile->version_mismatch_blocks++;
        block_current_profile->version_mismatch_pages += mismatched_pages;
        block_current_profile->hash_calls++;
        block_current_profile->hash_bytes += block.byte_span;
    }
#endif

    const bool hash_equal = cached_block_hash(block) == block.code_hash;
    if (code_write_census) [[unlikely]]
        note_code_revalidate_census(block.physical_start >> 12, hash_equal, block);
    if (!hash_equal) {
#if defined(PC_CI_RUNTIME_PROFILES)
        if (block_current_profile) [[unlikely]] {
            block_current_profile->hash_different++;
        }
#endif

        return cached_block_stale;
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    if (block_current_profile) [[unlikely]] {
        block_current_profile->hash_equal++;
    }
#endif

    block.visit_source_spans([&](u32, u32 physical, u32 span) {
        for (u32 b = 0; b < span; ++b) mark_code_byte(physical + b);
    });
    for (u32 n = 0; n < block.page_count; n++) {
        if (code_page_version[block.source_page(n)] != block.source_version(n)) {
#if defined(PC_CI_RUNTIME_PROFILES)
            if (block_current_profile) [[unlikely]] {
                block_current_profile->mark_calls++;
                block_current_profile->page_versions_advanced++;
                if (code_page_state && code_page_state[block.source_page(n)] != 1)
                    block_current_profile->protection_rearms++;
            }
#endif

            mark_code_page(block.source_page(n));
        }
        block.source_version(n) = code_page_version[block.source_page(n)];
    }
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
    if (!block.native_attach_attempted && native_state && !block.native) {
#if defined(PC_CI_RUNTIME_PROFILES)
        if (block_current_profile) [[unlikely]] block_current_profile->native_reattach++;
#endif

        native_attach(block);
    }
#endif
    return cached_block_hash_converged;
}

#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
template<variants V>
bool core<V>::rearm_cached_block_sources(const decoded_block &block) requires(hot_slow) {
    if (block.page_count <= 2)
        return block.page_count && host_mmu_rearm_code_pages(
            block.page[0], block.page_count == 2 ? block.page[1] : UINT32_MAX);
    if (!code_page_state || !code_page_version ||
        block.page_count > decoded_block::max_source_pages || !block.extra_sources) return false;
    for (u32 n = 0; n < block.page_count; ++n)
        if (block.source_page(n) >= (1u << 20)) return false;
#if !defined(__aarch64__)
    bool retry_pending = false;
    for (u32 n = 0; n < block.page_count; ++n) {
        const u32 page = block.source_page(n);
        if (code_page_state[page] == 2 || code_page_state[page] == 3) {
            mark_code_page(page);
            retry_pending = true;
        }
    }
    if (retry_pending) return false;
#endif
    for (u32 n = 0; n < block.page_count; ++n)
        mark_code_page(block.source_page(n));
    if (host_dispatch_code_write)
        for (u32 n = 0; n < block.page_count; ++n) {
            const u32 page = block.source_page(n);
            host_dispatch_code_write(bus_ptr, page << 12, 0, code_page_version[page],
                                     HOST_DISPATCH_CODE_WRITE_REARM);
        }
    return true;
}

template<variants V>
bool core<V>::host_mmu_rearm_code_pages(u32 first, u32 second) requires(hot_slow) {
    if (!code_page_state || !code_page_version || first >= (1u << 20) ||
        (second != UINT32_MAX && second >= (1u << 20))) return false;
    if (second == first) second = UINT32_MAX;
#if !defined(__aarch64__)
    bool retry_pending = false;
    for (u32 page : {first, second}) {
        if (page == UINT32_MAX) continue;
        if (code_page_state[page] == 2 || code_page_state[page] == 3) {
            mark_code_page(page);
            retry_pending = true;
        }
    }
    if (retry_pending) return false;
#endif
    for (u32 page : {first, second}) {
        if (page == UINT32_MAX) continue;
        mark_code_page(page);
    }
    for (u32 page : {first, second}) {
        if (page == UINT32_MAX) continue;
        if (host_dispatch_code_write)
            host_dispatch_code_write(bus_ptr, page << 12, 0, code_page_version[page],
                                     HOST_DISPATCH_CODE_WRITE_REARM);
    }
    return true;
}
#endif

template<variants V>
typename core<V>::cached_block_current_result core<V>::cached_block_current(
    decoded_block &block, u32 physical, u8 mode) {
    churn.block_current++;
    if (!block.valid || block.physical_start != physical ||
        (!physical_block_cache_enabled && block.mapping_epoch != mapping_epoch) ||
        block.mode != mode) {
#if defined(PC_CI_RUNTIME_PROFILES)
        if (block_current_profile) [[unlikely]] {
            const u32 reason = !block.valid                                               ? 0u
                : block.physical_start != physical                                        ? 1u
                : (!physical_block_cache_enabled && block.mapping_epoch != mapping_epoch) ? 2u
                : 3u;
            block_current_profile->identity_stale[reason]++;
        }
#endif

        return cached_block_stale;
    }
    for (u32 source = 1; source < block.page_count; ++source) {
        // The final page-straddling instruction also depends on the next linear page's current mapping.
        const u32 second_linear = (block.start_linear & 0xfffff000u) + source * 0x1000u;
        u32 second_physical = 0;
        if (!probe_translate_fetch(second_linear, second_physical) ||
            (second_physical >> 12) != block.source_page(source))
            return cached_block_stale;
    }
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    if constexpr (hot_slow)
        if (__atomic_load_n(&block.host_dispatch_rearm, __ATOMIC_ACQUIRE)) [[unlikely]] {
            if (cached_block_hash(block) != block.code_hash || !rearm_cached_block_sources(block))
                return cached_block_stale;
            block.visit_source_spans([&](u32, u32 physical, u32 span) {
                for (u32 b = 0; b < span; ++b) mark_code_byte(physical + b);
            });
            for (u32 n = 0; n < block.page_count; ++n)
                block.source_version(n) = code_page_version[block.source_page(n)];
            __atomic_store_n(&block.host_dispatch_rearm, 0, __ATOMIC_RELEASE);
        }
#endif
    const u32 page_count = block.page_count;
    __builtin_assume(page_count >= 1 && page_count <= decoded_block::max_source_pages);
    const bool mismatch0 =
        code_page_version[block.page[0]] != block.page_version[0];
    const bool mismatch1 = page_count >= 2 &&
        code_page_version[block.page[1]] != block.page_version[1];
    u32 mismatched_pages = static_cast<u32>(mismatch0) + mismatch1;
    if (page_count > 2) [[unlikely]]
        for (u32 n = 2; n < page_count; ++n)
            mismatched_pages += code_page_version[block.source_page(n)] != block.source_version(n);
#if defined(PC_CI_RUNTIME_PROFILES)
    if (block_current_profile) [[unlikely]]
        block_current_profile->page_checks += page_count;
#endif

    if (mismatched_pages) [[unlikely]] {
        churn.revalidate++;
        return cached_block_revalidate_changed(block, mismatched_pages);
    }

#if defined(PC_CI_RUNTIME_PROFILES)
    if (block_current_profile) [[unlikely]] block_current_profile->unchanged++;
#endif

#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
    if (!block.native_attach_attempted && native_state && !block.native) [[unlikely]] {
#if defined(PC_CI_RUNTIME_PROFILES)
        if (block_current_profile) [[unlikely]] block_current_profile->native_reattach++;
#endif

        native_attach(block);
    }
#endif
    return cached_block_unchanged;
}


template<variants V>
u64 core<V>::ci_instruction_cycles(const decoded_cell *cell) const {
    return cpu_clock() - ci_call_out_prefix + (!native_executing && cached_chain_active
        ? cached_block_cycles_before(cell) : 0);
}

template<variants V>
u32 core<V>::cached_block_cycles_before(const decoded_cell *cell) const {
    if constexpr (!traits::timing_p5 && !traits::timing_p6) return 0;
    if (native_executing) return native_settle_prefix;
    if (!active_cached_block || !cell) return 0;
    const decoded_cell *base = active_cached_block->cells.data();
    assert(cell >= base && cell <= base + active_cached_block->cells.size());
    u32 total = 0;
    if (const auto *region = active_cached_block->region_data()) {
        total = region->sites[cell - base].local_cycles;
    } else {
        for (const decoded_cell *p = base; p < cell; ++p)
            total += p->modeled_cycles;
    }
    return total;
}
