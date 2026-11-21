    [[nodiscard]] u32 phys(u32 seg, u32 off) const { return (segd[seg].base + off) & traits::addr_mask; }

    [[gnu::visibility("hidden")]] void span_chk(u32 seg, u32 off, u32 size) {
        // 386: an access past the segment limit faults #SS via SS, else #GP.
        if (!traits::isa386) return;
        if (!segd[seg].valid) fault(seg == SEG_SS ? 12 : 13);
        u64 hi = static_cast<u64>(off) + size - 1;
        bool bad;
        if (segd[seg].ed) { // expand-down: valid range is (limit, upper_bound]
            u32 top = segd[seg].db ? 0xFFFFFFFFu : 0xFFFFu;
            bad = off <= segd[seg].limit || hi > top;
        } else {
            bad = hi > segd[seg].limit;
        }
        if (bad) fault(seg == SEG_SS ? 12 : 13);
        // 486 alignment check: only at CPL 3 with both CR0.AM and EFLAGS.AC set.
        // Alignment is judged on the linear address, not the segment offset. #AC covers data
        // accesses only. Hardware reports #PF ahead of #AC on an access that would raise both.
        if (traits::isa486 && (regs.CR0 & 0x00040000u) && regs.F.AC && cpl() == 3) {
            const u32 lin = segd[seg].base + off;
            if ((size == 2 || size == 4 || size == 8) && (lin & (size - 1))) fault_err(17, 0);
        }
    }

    // The board's adapter hole, a PC's 640K-1MB adapter/BIOS/VGA space, is not DRAM.
    [[nodiscard]] u8 *ram_at(u32 p, u32 n) const {
        if (p >= fast_ram_limit || n > fast_ram_limit - p) return nullptr;
        if (p < fast_ram_hole_end && p + n > fast_ram_hole_begin) return nullptr;
        if (pending_ram(p, n)) return nullptr;
        return fast_ram + p;
    }

    void invalidate_tlb_host_pages() {
        if (!tlb) return;
        for (u32 n = 0; n < 2048; n++) tlb[n].host_page = nullptr;
    }

    [[gnu::always_inline, nodiscard]] bool software_mmu_active() const {
        return software_mmu_enabled && traits::isa386 && (regs.CR0 & 0x80000000u);
    }

    template<bool AssumePaged = false, bool AssumeUser = false>
    [[gnu::always_inline, nodiscard]] u8 *software_mmu_at(
        u32 linear, u32 n, bool write, u32 *physical = nullptr, bool supervisor = false) {
        static_assert(!AssumeUser || AssumePaged);
        if constexpr (!AssumePaged) {
            if (!software_mmu_active()) return nullptr;
        }
        if ((linear & 0xFFFu) > 0x1000u - n) return nullptr;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (ci_profile) [[unlikely]] {
            ci_profile->software_mmu_lookups++;
            if (write) ci_profile->software_mmu_write_lookups++;
        }
#endif

        tlb_entry &entry = tlb[(linear >> 12) & 2047];
        const u32 expected_tag = (linear >> 12) + 1;
        if ((AssumeUser ? entry.user_tag : entry.tag) != expected_tag || !entry.host_page)
            return nullptr;
        bool user = true;
        if constexpr (!AssumeUser) {
            const u8 effective_cpl =
                effective_access_cpl();
            user = !supervisor && effective_cpl == 3;
            if (user && !(entry.permissions & 1)) return nullptr;
        }
        if (write) {
            if constexpr (AssumeUser) {
                if (!(entry.permissions & 2)) return nullptr;
            } else {
                if (!(entry.permissions & 2) && (user || (regs.CR0 & 0x10000u)))
                    return nullptr;
            }
            if (!(entry.permissions & 4)) return nullptr;
        }
#if defined(PC_CI_RUNTIME_PROFILES)
        if (ci_profile) [[unlikely]] {
            ci_profile->software_mmu_hits++;
            if (write) ci_profile->software_mmu_write_hits++;
        }
#endif

        const u32 offset = linear & 0xFFFu;
        if (physical) *physical = entry.physical_page | offset;
        return entry.host_page + offset;
    }

    // A live TLB entry remains authoritative until invalidated, even if a guest edited its PTE.
    [[nodiscard]] bool can_translate_fetch(u32 linear) const {
        u32 physical;
        return probe_translate_fetch(linear, physical, true);
    }

    template<bool RamOnly = false>
    [[nodiscard]] bool probe_translate_fetch(u32 linear, u32 &physical,
                                              bool instruction_token = false) const {
        if (instruction_token && d.fetch_phys_valid &&
            d.fetch_linear_page == (linear & 0xFFFFF000u)) {
            physical = d.fetch_physical_page | (linear & 0xFFFu);
            return true;
        }
        if (!traits::isa386 || !(regs.CR0 & 0x80000000u)) { physical = backing_physical(linear); return true; }
        const bool user = effective_access_cpl() == 3;
        const tlb_entry &cached = tlb[(linear >> 12) & 2047];
        if (cached.tag == (linear >> 12) + 1) {
            physical = cached.physical_page | (linear & 0xFFFu);
            return !user || (cached.permissions & 1);
        }
        const auto read_table = [this](u32 address, u32 &value) {
            address = backing_physical(address);
            if constexpr (RamOnly) {
                const u8 *ram = ram_at(address, sizeof(value));
                if (!ram) return false;
                memcpy(&value, ram, sizeof(value));
            } else value = peek_phys32(address);
            return true;
        };
        u32 pde, pte;
        if (!read_table((regs.CR3 & 0xFFFFF000u) + ((linear >> 22) << 2), pde))
            return false;
        if (!(pde & 1)) return false;
        if (large_page(pde)) {
            if (large_page_reserved(pde)) return false;
            physical = backing_physical(large_page_base(linear, pde)) | (linear & 0xfff);
            return !user || (pde & 4);
        }
        if (!read_table((pde & 0xFFFFF000u) + (((linear >> 12) & 0x3FFu) << 2), pte))
            return false;
        physical = backing_physical(pte & 0xFFFFF000u) | (linear & 0xFFFu);
        return (pte & 1) && (!user || (pde & pte & 4));
    }

    [[nodiscard]] u32 translate_fetch(u32 linear) {
        const u32 linear_page = linear & 0xFFFFF000u;
        if (!d.fetch_phys_valid || d.fetch_linear_page != linear_page) {
            const u32 physical = xlate(linear, false);
            d.fetch_linear_page = linear_page;
            d.fetch_physical_page = physical & 0xFFFFF000u;
            d.fetch_phys_valid = true;
        }
        return d.fetch_physical_page | (linear & 0xFFFu);
    }

    [[gnu::always_inline, nodiscard]] const u8 *host_mmu_read_at(u32 linear, u32 n) const {
        if (!cached_chain_host_mmu ||
            (linear & 0xFFFu) > 0x1000u - n)
            return nullptr;
#if !defined(PC_CI_RAW_WINDOW)
        if (software_mmu_enabled) return nullptr;
#endif
        return host_mmu_window + linear;
    }

    [[gnu::always_inline, nodiscard]] u8 *host_mmu_write_at(u32 linear, u32 n) const {
        if (!cached_chain_host_mmu ||
            (linear & 0xFFFu) > 0x1000u - n)
            return nullptr;
#if !defined(PC_CI_RAW_WINDOW_WRITES)
        if (software_mmu_enabled) return nullptr;
#endif
        return host_mmu_write_window + linear;
    }

    [[gnu::always_inline, nodiscard]] const u8 *host_mmu_raw_read_at(u32 linear) const {
        return host_mmu_window + linear;
    }

    [[gnu::always_inline, nodiscard]] u8 *host_mmu_raw_write_at(u32 linear) const {
        return host_mmu_write_window + linear;
    }
    struct prepared_host_access {
        u8 *host{};
        u32 physical{};
        bool translated{};
    };
    [[nodiscard]] prepared_host_access prepare_host_access(u32 linear, u32 n, bool write) {
        prepared_host_access out{};
        if (!host_mmu_mapping_flags || !host_mmu_physical_page ||
            (linear & 0xFFFu) > 0x1000u - n)
            return out;
#if defined(PC_CI_HOST_MMU_SOLE_TRANSLATION)
        if (!(regs.CR0 & 0x80000000u) || access_cpl_active() || !host_mmu_cpl_admitted()) {
            out.physical = xlate(linear, write);
            out.translated = true;
            return out;
        }
#else
        if (!cached_chain_host_mmu) return out;
#endif
        const u32 linear_page = linear >> 12;
        const u8 required = host_mmu_alias_bit(write);
        if (__atomic_load_n(&host_mmu_mapping_flags[linear_page], __ATOMIC_ACQUIRE) & required) {
            out.physical = host_mmu_mapped_physical(linear);
            out.translated = true;
        } else {
#if defined(PC_CI_HOST_MMU_SOLE_TRANSLATION)
            if (!host_mmu_translate<false>(linear, write, out.physical)) {
                out.physical = xlate(linear, write);
                out.translated = true;
                return out;
            }
#else
            out.physical = xlate(linear, write);
#endif
            out.translated = true;
            if (!host_mmu_map || !host_mmu_map(bus_ptr, linear, out.physical, write)) return out;
        }
        if (!cached_chain_host_mmu) return out;
        u8 *window = write ? host_mmu_write_window : host_mmu_window;
        out.host = window + linear;
        return out;
    }

    [[nodiscard]] u32 checked_data_xlate(u32 linear, u32 n, bool write) {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (native_lockstep && bus_ptr == this) return xlate(linear, write);
#endif
        const auto prepared = prepare_host_access(linear, n, write);
        return prepared.translated ? prepared.physical : xlate(linear, write);
    }

    [[gnu::always_inline, nodiscard]] const u8 *stack_host_read_at(u32 linear, u32 n) {
        if (!stack_cache_enabled) return host_mmu_read_at(linear, n);
        if (!cached_chain_host_mmu ||
            (linear & 0xFFFu) > 0x1000u - n)
            return nullptr;
#if !defined(PC_CI_RAW_WINDOW)
        if (software_mmu_enabled) return nullptr;
#endif
        const u32 linear_page = linear & 0xFFFFF000u;
        if (stack_cache_linear_page != linear_page) {
            stack_cache_linear_page = linear_page;
            stack_cache_read_page = host_mmu_window + linear_page;
            stack_cache_write_page =
                host_mmu_write_window + linear_page;
        }
        return stack_cache_read_page + (linear & 0xFFFu);
    }

    [[gnu::always_inline, nodiscard]] u8 *stack_host_write_at(u32 linear, u32 n) {
        if (!stack_cache_enabled || !cached_chain_host_mmu ||
            (linear & 0xFFFu) > 0x1000u - n)
            return nullptr;
#if !defined(PC_CI_RAW_WINDOW_WRITES)
        if (software_mmu_enabled) return nullptr;
#endif
        const u32 linear_page = linear & 0xFFFFF000u;
        if (stack_cache_linear_page != linear_page) {
            stack_cache_linear_page = linear_page;
            stack_cache_read_page = host_mmu_window + linear_page;
            stack_cache_write_page = host_mmu_write_window + linear_page;
        }
        return stack_cache_write_page + (linear & 0xFFFu);
    }

    [[gnu::always_inline, nodiscard]] u32 host_mmu_mapped_physical(u32 linear) const {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        const u32 page =
            __atomic_load_n(&host_mmu_physical_page[linear >> 12], __ATOMIC_ACQUIRE) - 1;
        return (page << 12) | (linear & 0xFFFu);
    }

    [[gnu::always_inline]] void bump_code_page(u32 physical_page) {
        bump_code_page_span(physical_page << 12, 1u << 12);
    }

    [[gnu::always_inline]] static bool code_write_overlaps_owner_source(
        const decoded_block &owner, u32 physical, u32 size) {
        if (!size) return false;
        const u64 write_end = static_cast<u64>(physical) + size;
        if (const auto *region = owner.region_data()) {
            for (const auto &span : region->sources)
                if (physical < static_cast<u64>(span.physical) + span.length &&
                    write_end > span.physical) return true;
            return false;
        }
        const u32 first_start = owner.physical_start;
        const u32 first_size = std::min<u32>(
            owner.byte_span, 0x1000u - (owner.physical_start & 0xFFFu));
        const u32 source_start[2] = {
            first_start,
            owner.page_count > 1 ? owner.page[1] << 12 : UINT32_MAX};
        const u32 source_end[2] = {
            first_start + first_size,
            owner.page_count > 1
                ? (owner.page[1] << 12) + owner.source_size(1) : 0};
        for (u32 n = 0; n < 2; n++) {
            if (source_start[n] == UINT32_MAX || source_end[n] <= source_start[n]) continue;
            if (static_cast<u64>(physical) < source_end[n] && write_end > source_start[n])
                return true;
        }
        if (owner.page_count > 2) [[unlikely]]
            for (u32 n = 2; n < owner.page_count; ++n) {
                const u32 start = owner.source_begin(n);
                const u64 end = static_cast<u64>(start) + owner.source_size(n);
                if (static_cast<u64>(physical) < end && write_end > start) return true;
            }
        return false;
    }

    template<bool instruction_write = true>
    [[gnu::always_inline]] void bump_code_page_span(u32 physical, u32 size) {
        if (!code_page_version) return;
        const u32 physical_page = physical >> 12;
#if !defined(__aarch64__)
        if (host_mmu_code_write_retry_page == physical_page) [[unlikely]] {
            if constexpr (instruction_write) {
            if (native_executing) {
#if (defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)) || defined(EMUSYNE_X64_PARA)
                native_note_code_write(physical, size);
#else
                const u64 write_end = static_cast<u64>(physical) + size;
                for (u32 n = 0; n < 2; n++) {
                    const u32 source_start = native_checked_write_source_start[n];
                    const u32 source_end = native_checked_write_source_end[n];
                    if (source_start == UINT32_MAX || source_end <= source_start) continue;
                    if (static_cast<u64>(physical) < source_end && write_end > source_start) {
                        native_checked_write_self_invalidated = true;
                        break;
                    }
                }
#endif
            } else if ((cached_chain_active || virtual_block_active) && active_cached_block &&
                       code_write_overlaps_owner_source(
                           *active_cached_block, physical, size)) {
                if (!native_code_write_ci_resume_exit_after_retry)
                    native_code_write_ci_resume_self_write++;
                native_code_write_ci_resume_exit_after_retry = true;
            }
            }
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
            if constexpr (host_dispatch) {
                u32 &version = code_page_version[physical_page];
                if (++version == 0) version = 1;
                if (host_dispatch_code_write)
                    host_dispatch_code_write(bus_ptr, physical, size, version,
                                             HOST_DISPATCH_CODE_WRITE_COMMIT);
                else if (host_dispatch_invalidate)
                    host_dispatch_invalidate(bus_ptr, physical_page);
                host_mmu_code_write_dispatch_committed = true;
            }
#endif
            host_mmu_finish_code_write(physical_page);
            return;
        }
#endif
        u32 &version = code_page_version[physical_page];
        if (!version) return;
        hash_memo.valid = false;
#if defined(PC_CODE_WRITE_PROFILE)
        profile_code_write_touch(physical, size);
#endif
        if (code_page_spans) [[likely]] {
#if defined(PC_CHURN_CENSUS) || defined(PC_CI_RUNTIME_PROFILES)
            bump_total++;
#endif
            const u32 off = physical & 0xFFFu;
            u32 end = off + size - 1;
            if (end > 0xFFFu) end = 0xFFFu;
            u64 m = 0;
            for (u32 c = off >> 6; c <= (end >> 6); c++) m |= 1ull << c;
            if (!(code_page_spans[physical >> 12] & m) ||
                !code_bytes_overlap(physical, end - off + 1)) {
#if defined(PC_CODE_WRITE_PROFILE)
                code_write_frame_current.offspan++;
#endif
#if defined(PC_CHURN_CENSUS) || defined(PC_CI_RUNTIME_PROFILES)
                bump_offspan++;
#endif
                return;
            } else {
#if defined(PC_CODE_WRITE_PROFILE)
                code_write_frame_current.span_hits++;
#endif
            }
#if defined(PC_CI_RUNTIME_PROFILES)
            note_code_bump(physical);
#endif
            clear_code_bytes(physical, end - off + 1);
#if defined(PC_CODE_WRITE_PROFILE)
        } else {
            code_write_frame_current.span_hits++;
#endif
        }
        if (code_write_census) [[unlikely]] note_code_write_census(physical, size);
        if constexpr (instruction_write) {
        if (native_executing) [[unlikely]] {
#if (defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)) || defined(EMUSYNE_X64_PARA)
            native_note_code_write(physical, size);
#else
            const u64 write_end = static_cast<u64>(physical) + size;
            for (u32 n = 0; n < 2; n++) {
                const u32 source_start = native_checked_write_source_start[n];
                const u32 source_end = native_checked_write_source_end[n];
                if (source_start == UINT32_MAX || source_end <= source_start) continue;
                if (static_cast<u64>(physical) < source_end && write_end > source_start) {
                    native_checked_write_self_invalidated = true;
                    break;
                }
            }
#endif
        } else if ((cached_chain_active || virtual_block_active) && active_cached_block) [[unlikely]] {
            if (code_write_overlaps_owner_source(*active_cached_block, physical, size))
                native_code_write_ci_resume_exit_after_retry = true;
        }
        }
#if defined(PC_CODE_WRITE_PROFILE)
        profile_code_write_bump_page(physical);
        code_write_frame_current.version_bumps++;
#endif
        if (++version == 0) version = 1;
        clear_code_bytes(physical, size);
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
        if constexpr (host_dispatch) {
            if (host_dispatch_code_write)
                host_dispatch_code_write(bus_ptr, physical, size, version,
                                         HOST_DISPATCH_CODE_WRITE_COMMIT);
            else if (host_dispatch_invalidate)
                host_dispatch_invalidate(bus_ptr, physical >> 12);
        }
#endif
    }

    void mark_code_page(u32 physical_page) {
        u32 &version = code_page_version[physical_page];
        const bool first_code = version == 0;
        if (first_code) version = 1;
        if (code_page_state) {
            u8 &state = code_page_state[physical_page];
            if (state == 0) {
                state = 1;
                if (host_mmu_code_page) host_mmu_code_page(bus_ptr, physical_page);
#if !defined(__aarch64__)
            } else if (state == 2) {
                state = 3;
#endif
            }
        }
        if (!first_code) return;
        if (!tlb) return;
        const u32 physical_base = physical_page << 12;
        for (u32 n = 0; n < 2048; n++) {
            tlb_entry &entry = tlb[n];
            if (entry.tag && entry.physical_page == physical_base) {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
                mmu_watch::note("code-tag-revoke", (entry.tag - 1) << 12,
                    entry.physical_page, entry.tag, entry.pte_address, entry.permissions,
                    0, cached_chain_master_cycles ? *cached_chain_master_cycles : 0,
                    regs.EIP, native_executing, true);
#endif
                entry.tag = 0;
                entry.user_tag = 0;
            }
        }
    }

    [[nodiscard]] bool one_page(u32 lin, u32 off, u32 n) const {
        return n && n - 1 <= 0xffffffffu - off &&
               succ(off, n - 1) == off + n - 1 && (lin & 0xFFFu) <= 0x1000u - n;
    }

    // SS.B, not the instruction's address-size prefix, controls stack-pointer wrapping.
    [[nodiscard]] static bool one_linear_page(u32 lin, u32 off, u32 n) {
        return n && n - 1 <= 0xffffffffu - off && (lin & 0xFFFu) <= 0x1000u - n;
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    void note_read_span(u32 lin, u32 n) {
        if (ci_profile && (lin & 0xFFFu) > 0x1000u - n) [[unlikely]]
            ci_profile->page_straddling_reads++;

    }

#endif
    void write_cr3(u32 value) {
        value &= 0xFFFFF000u;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (ci_profile) [[unlikely]] ci_profile->note_cr3_write(value);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        if (tlb_profile) [[unlikely]]
            tlb_profile->note_cr3(regs.CR3, value, segd[SEG_CS].base + regs.EIP);
#endif

        regs.CR3 = value;
#if defined(PC_MEMORY_TIMING)
        if (memory_observer && memory_observer->active)
            for (auto &m : memory_observer->models) m.reload_cr3(regs.CR3, (regs.CR4 & 0x80) != 0);
#endif
        flush_tlb();
#if defined(PC_MEMORY_TIMING)
        if (memory_observer && memory_observer->active)
            memory_timing_pressure(true, memory_observer->current_frame + 1);
#endif
        if (block_boundary) block_boundary(bus_ptr);
    }

    void write_cr4(u32 value) {
        constexpr u32 implemented = 4u | (traits::isa_pse ? 0x10u : 0u) |
            (traits::isa686 ? 0x100u : 0u) | (traits::isa_fxsr ? 0x200u : 0u) |
            (traits::isa_sse ? 0x400u : 0u);
        value &= implemented;
        const bool pse_changed = (regs.CR4 ^ value) & 0x10;
        regs.CR4 = value;
        if (pse_changed) {
            flush_tlb(true);
            invalidate_stack_cache();
#if defined(PC_MEMORY_TIMING)
            if (memory_observer && memory_observer->active)
                for (auto &m : memory_observer->models) m.flush_translations();
#endif
            if (block_boundary) block_boundary(bus_ptr);
            virtual_end() = true;
        }
    }

    void write_cr0(u32 value) {
        const bool paging_changed = (regs.CR0 ^ value) & 0x80000000u;
#if defined(PC_MEMORY_TIMING)
        if (paging_changed && memory_observer && memory_observer->active)
            for (auto &m : memory_observer->models) m.flush_translations();
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        if (paging_changed && tlb_profile) [[unlikely]] tlb_profile->cr0_paging_changes++;
#endif

        regs.CR0 = value;
        native_mask_refresh();
        if (paging_changed) flush_tlb();
        if (paging_changed && block_boundary) block_boundary(bus_ptr);
    }

    void flush_tlb(bool discard_all = false) {
        if (tlb) memset(tlb.get(), 0, sizeof(tlb_entry) * 2048);
        if (discard_all && host_mmu_flush_all) host_mmu_flush_all(bus_ptr);
        else if (host_mmu_flush) host_mmu_flush(bus_ptr);
        if (++mapping_epoch == 0) {
            mapping_epoch = 1;
        }
        invalidate_fetch_a_cache(discard_all || host_mmu_context_token == 0);
        native_ret_sp = 0;
    }

    void invalidate_tlb(u32 lin) {
        bool host_done = false;
#if defined(PC_CI_HOST_MMU_SOLE_TRANSLATION)
        if (traits::isa_pse && (regs.CR4 & 0x10) && host_mmu_invalidate_page) {
            const u32 directory = backing_physical(regs.CR3 & 0xFFFFF000u);
            const u32 pde = rd_phys32(backing_physical(directory + ((lin >> 22) << 2)));
            bool large_cached = !tlb;
            const u32 first = (lin >> 22) << 10;
            for (u32 page = first; page < first + 1024 && !large_cached; ++page) {
                const tlb_entry &entry = tlb[page & 2047];
                large_cached = entry.tag == page + 1 && (entry.pte_address >> 12) == (directory >> 12);
            }
            host_done = !large_cached && (pde & 0x81u) == 1u &&
                        host_mmu_invalidate_page(bus_ptr, lin, directory);
        }
#endif
        if (traits::isa_pse && (regs.CR4 & 0x10) && !host_done) {
            flush_tlb(true);
            invalidate_stack_cache();
#if defined(PC_MEMORY_TIMING)
            if (memory_observer && memory_observer->active)
                for (auto &m : memory_observer->models) m.flush_translations();
#endif
            if (block_boundary) block_boundary(bus_ptr);
            return;
        }
#if defined(PC_MEMORY_TIMING)
        if (memory_observer && memory_observer->active)
            for (auto &m : memory_observer->models) m.invlpg(lin);
#endif
        if (tlb) {
            tlb_entry &entry = tlb[(lin >> 12) & 2047];
            if (entry.tag == (lin >> 12) + 1) {
                entry.tag = 0;
                entry.user_tag = 0;
            }
        }
#if defined(PC_CI_RUNTIME_PROFILES)
        if (ci_profile) [[unlikely]] ci_profile->note_invlpg(lin);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        if (tlb_profile) [[unlikely]] tlb_profile->invlpgs++;
#endif

        if (!host_done) {
            if (host_mmu_invalidate) host_mmu_invalidate(bus_ptr, lin);
            else if (host_mmu_flush) host_mmu_flush(bus_ptr);
        }
        if (++mapping_epoch == 0) {
            mapping_epoch = 1;
        }
        invalidate_fetch_a_cache();
        native_ret_sp = 0;
        if (block_boundary) block_boundary(bus_ptr);
    }

    [[nodiscard]] u32 peek_phys32(u32 a) const {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (native_lockstep && bus_ptr == this)
            return const_cast<core *>(this)->native_lockstep_page_read32(a, false);
#endif
        if (const u8 *r = ram_at(a, 4))
            return r[0] | (r[1] << 8) | (r[2] << 16) | (static_cast<u32>(r[3]) << 24);
        const u8 b0 = read8(bus_ptr, a);
        const u8 b1 = read8(bus_ptr, a + 1);
        const u8 b2 = read8(bus_ptr, a + 2);
        const u8 b3 = read8(bus_ptr, a + 3);
        return b0 | (static_cast<u32>(b1) << 8) | (static_cast<u32>(b2) << 16) |
               (static_cast<u32>(b3) << 24);
    }

    // page-table walk uses physical addresses, never re-translated
    [[nodiscard]] u32 rd_phys32(u32 a) {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (native_lockstep && bus_ptr == this) return native_lockstep_page_read32(a);
#endif
        if (const u8 *r = ram_at(a, 4))
            return r[0] | (r[1] << 8) | (r[2] << 16) | (static_cast<u32>(r[3]) << 24);
        return phys_r32(a);
    }

    template<bool instruction_write>
    void wr_phys8_origin(u32 a, u8 v) {
#if defined(PC_MEMORY_TIMING)
        memory_timing_ad(a, v);
#endif
        if (host_mmu_internal_write) host_mmu_internal_write(bus_ptr, a, true);
        record_ad_write(a, v);
        if constexpr (instruction_write) note_code_write(a, 1);
        else bump_code_page_span<false>(a, 1);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (native_lockstep && bus_ptr == this) {
            native_lockstep_page_write8(a, v);
            if (host_mmu_internal_write) host_mmu_internal_write(bus_ptr, a, false);
            return;
        }
#endif
        if (u8 *r = ram_at(a, 1)) *r = v;
        else write8(bus_ptr, a, v);
        if (host_mmu_internal_write) host_mmu_internal_write(bus_ptr, a, false);
    }

    void wr_phys8(u32 a, u8 v) { wr_phys8_origin<true>(a, v); }
    void wr_fetch_accessed8(u32 a, u8 v) { wr_phys8_origin<false>(a, v); }
    // #PF: CR2 = faulting linear address; error code bits = P(present) | W(write) | U(user).
    [[noreturn]] void pf(u32 lin, bool write, bool user, u32 present);
    template<u8 CacheKind>
    u32 walk_xlate(u32 lin, bool write, bool supervisor,
                   host_mmu_page_state *host_state = nullptr) {
#if defined(PC_MEMORY_TIMING)
        if (memory_observer && memory_observer->active) ++memory_observer->lazy_walks;
#endif
        u8 effective_cpl = effective_access_cpl();
        bool user = !supervisor && effective_cpl == 3;
        u32 pde_a = backing_physical((regs.CR3 & 0xFFFFF000u) + ((lin >> 22) << 2));
        u32 pde = rd_phys32(pde_a);
        if (!(pde & 1)) pf(lin, write, user, 0);
        const bool large = large_page(pde);
        if (large && large_page_reserved(pde)) pf(lin, write, user, 9);
        u32 pte_a = backing_physical(large ? pde_a : (pde & 0xFFFFF000u) + (((lin >> 12) & 0x3FFu) << 2));
#if defined(PC_CI_RUNTIME_PROFILES)
        if (ci_profile) [[unlikely]] ci_profile->note_page_table_page(pte_a);
#endif

        u32 pte = large ? pde : rd_phys32(pte_a);
        if (!(pte & 1)) pf(lin, write, user, 0);
        bool page_user = (pde & 4) && (pte & 4); // U/S is the AND of both levels
        bool page_write = (pde & 2) && (pte & 2); // R/W is the AND of both levels
        if (user && !page_user) pf(lin, write, user, 1); // present but inaccessible from ring 3
        if (write && !page_write && (user || (regs.CR0 & 0x10000u))) pf(lin, write, user, 1); // WP
        if (!large && !(pde & 0x20)) wr_phys8(pde_a, static_cast<u8>(pde | 0x20)); // PDE Accessed
#if defined(PC_CI_RUNTIME_PROFILES)
        if (write && !(pte & 0x40u) && tlb_profile) [[unlikely]]
            tlb_profile->dirty_transitions++;
#endif

        u8 nl = static_cast<u8>(pte | 0x20 | (write ? 0x40u : 0u)); // PTE Accessed (+ Dirty on write)
        if (nl != (pte & 0xFF)) wr_phys8(pte_a, nl);
        const u32 physical_page = backing_physical(large ? large_page_base(lin, pde) : pte & 0xFFFFF000u);
        if (host_state) {
            host_state->physical_page = physical_page;
            host_state->directory_page = backing_physical(regs.CR3 & 0xFFFFF000u);
            host_state->table_page = large ? host_state->directory_page : backing_physical(pde & 0xFFFFF000u);
            host_state->pte_address = pte_a;
            host_state->permissions = static_cast<u8>((page_user ? 1 : 0) |
                                                       (page_write ? 2 : 0) |
                                                       (write || (pte & 0x40) ? 4 : 0));
            host_state->read_ready = !user || page_user;
            host_state->write_ready = host_state->read_ready &&
                                      (page_write || (!user && !(regs.CR0 & 0x10000u))) &&
                                      (host_state->permissions & 4);
        }
        if constexpr (CacheKind != 0) {
            const u32 tlb_index = (lin >> 12) & 2047;
            tlb_entry &cached = tlb[tlb_index];
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            mmu_watch::note("walk-fill", lin, physical_page, cached.tag,
                cached.pte_address, cached.permissions,
                host_mmu_mapping_flags ? host_mmu_mapping_flags[lin >> 12] : 0,
                cached_chain_master_cycles ? *cached_chain_master_cycles : 0,
                regs.EIP, native_executing, true);
#endif
            cached.tag = (lin >> 12) + 1;
            cached.user_tag = page_user ? cached.tag : 0;
            cached.physical_page = physical_page;
            cached.pte_address = pte_a;
            cached.permissions = static_cast<u8>((page_user ? 1 : 0) |
                                                 (page_write ? 2 : 0) |
                                                 (write || (pte & 0x40) ? 4 : 0)
                                                 | (code_page_version &&
                                                    code_page_version[physical_page >> 12]
                                                        ? 8 : 0)
                                                 );
            cached.host_page = CacheKind == 1 && software_mmu_enabled
                ? ram_at(physical_page, 0x1000) : nullptr;
        }
        return physical_page | (lin & 0xFFFu);
    }

    // linear -> physical. Identity unless CR0.PG.
    u32 xlate(u32 lin, bool write, bool supervisor = false) {
        const bool paging = traits::isa386 && (regs.CR0 & 0x80000000u);
#if defined(PC_CI_RUNTIME_PROFILES)
        if (ci_profile) [[unlikely]] ci_profile->note_xlate(lin, paging);
#endif

        if (!paging) return backing_physical(lin);
        u8 effective_cpl = effective_access_cpl();
        bool user = !supervisor && effective_cpl == 3;
        const u32 tlb_index = (lin >> 12) & 2047;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (native_lockstep && bus_ptr == this) native_lockstep_tlb_touch(tlb_index);
#endif
        tlb_entry &cached = tlb[tlb_index];
        if (cached.tag == (lin >> 12) + 1) {
            const bool page_user = cached.permissions & 1;
            const bool page_write = cached.permissions & 2;
            if (user && !page_user) pf(lin, write, user, 1);
            if (write && !page_write && (user || (regs.CR0 & 0x10000u)))
                pf(lin, write, user, 1);
            if (write && !(cached.permissions & 4)) {
                // A read-filled entry has not made the guest PTE dirty yet. Hardware remembers
                // that transition in the TLB; after it happens once, clearing D without INVLPG
                // leaves it clear until the translation is invalidated.
                u8 pte_low;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
                if (native_lockstep && bus_ptr == this)
                    pte_low = native_lockstep_page_read8(cached.pte_address);
                else
#endif
                if (const u8 *r = ram_at(cached.pte_address, 1)) pte_low = *r;
                else pte_low = read8(bus_ptr, cached.pte_address);
                wr_phys8(cached.pte_address, pte_low | 0x40u);
                cached.permissions |= 4;
#if defined(PC_CI_RUNTIME_PROFILES)
                if (tlb_profile) [[unlikely]] tlb_profile->dirty_transitions++;
#endif

            }
            if (software_mmu_enabled && !cached.host_page)
                cached.host_page = ram_at(cached.physical_page, 0x1000);
            return cached.physical_page | (lin & 0xFFFu);
        }
        return walk_xlate<1>(lin, write, supervisor);
    }

    u32 reuse_xlate_for_write(u32 lin, u32 physical) {
        if (!traits::isa386 || !(regs.CR0 & 0x80000000u)) return physical;
        const u8 effective_cpl = effective_access_cpl();
        const bool user = effective_cpl == 3;
        const u32 tlb_index = (lin >> 12) & 2047;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (native_lockstep && bus_ptr == this) native_lockstep_tlb_touch(tlb_index);
#endif
        tlb_entry &cached = tlb[tlb_index];
        if (cached.tag != (lin >> 12) + 1 ||
            cached.physical_page != (physical & 0xFFFFF000u))
            return xlate(lin, true);
        const bool page_user = cached.permissions & 1;
        const bool page_write = cached.permissions & 2;
        if (user && !page_user) pf(lin, true, user, 1);
        if (!page_write && (user || (regs.CR0 & 0x10000u))) pf(lin, true, user, 1);
        if (!(cached.permissions & 4)) {
            u8 pte_low;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (native_lockstep && bus_ptr == this)
                pte_low = native_lockstep_page_read8(cached.pte_address);
            else
#endif
            if (const u8 *r = ram_at(cached.pte_address, 1)) pte_low = *r;
            else pte_low = read8(bus_ptr, cached.pte_address);
            wr_phys8(cached.pte_address, pte_low | 0x40u);
            cached.permissions |= 4;
#if defined(PC_CI_RUNTIME_PROFILES)
            if (tlb_profile) [[unlikely]] tlb_profile->dirty_transitions++;
#endif

        }
        return physical;
    }
